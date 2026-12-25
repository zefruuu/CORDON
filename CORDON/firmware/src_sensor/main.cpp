#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>
#include <Preferences.h>
#include <math.h>
#include <RadioLib.h>
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "protocol.h"

#ifndef SENSOR_NODE_ID
#define SENSOR_NODE_ID          1
#endif

#ifndef SENSOR_DEEP_SLEEP
#define SENSOR_DEEP_SLEEP       0
#endif

#ifndef FILTER_FALSE_ALARMS
#define FILTER_FALSE_ALARMS     0
#endif

#define QMC5883L_ADDR              0x0D
#define HMC5883L_ADDR              0x1E
#define METAL_DELTA_THRESHOLD_UT   12.5f  // 12.5 uT (1500 LSB on QMC5883L +/-2G; 102.5 LSB on HMC5883L +/-1.9G)
#define VEHICLE_DELTA_THRESHOLD_UT 70.8f  // 70.8 uT (8500 LSB on QMC5883L +/-2G; 580.6 LSB on HMC5883L +/-1.9G)
#define VERIFY_WINDOW_MS           1500
#define SAMPLE_INTERVAL_MS         50     // 20 Hz Sensor Fusion loop
#define RCWL_WARMUP_MS             2200   // RCWL-0516 stabilization after MOSFET power-on
#define QMC_ONLY_WARMUP_MS         40     // Fast power-on for quiet hourly EMA drift check
#define TRIGGER_COOLDOWN_MS        3000
#define HEARTBEAT_INTERVAL_MS      60000
#define SLEEP_HEARTBEAT_US         (3600ULL * 1000000ULL)  // 1 hour timer wakeup in field mode

// Silent Adaptive EMA background drift parameters (updated ONLY on quiet wakeups, never during alarm)
#define EMA_ALPHA                  0.08f
#define EMA_MAX_DELTA_UT           5.0f   // 5.0 uT: ignore parked metal or sudden anomaly
#define EMA_MAX_SPREAD_UT          1.0f   // 1.0 uT: require magnetically quiet environment

enum MagChipType : uint8_t {
    MAG_NONE     = 0,
    MAG_QMC5883L = 1,
    MAG_HMC5883L = 2
};

CC1101 radio = new Module(PIN_CC1101_CS, PIN_CC1101_GDO0, RADIOLIB_NC, RADIOLIB_NC, SPI);

RTC_DATA_ATTR uint32_t rtcBootEpoch     = 0;
RTC_DATA_ATTR uint16_t rtcSeqNumber     = 0;
RTC_DATA_ATTR bool     rtcMagCalibrated = false;
RTC_DATA_ATTR uint8_t  rtcMagType       = MAG_NONE;
RTC_DATA_ATTR float    rtcMagLsbPerUt   = 120.0f;
RTC_DATA_ATTR int16_t  rtcMagBaseX      = 0;
RTC_DATA_ATTR int16_t  rtcMagBaseY      = 0;
RTC_DATA_ATTR int16_t  rtcMagBaseZ      = 0;
RTC_DATA_ATTR float    rtcMagBaseXf     = 0.0f;
RTC_DATA_ATTR float    rtcMagBaseYf     = 0.0f;
RTC_DATA_ATTR float    rtcMagBaseZf     = 0.0f;

bool     magOk           = false;
bool     radioReady      = false;
bool     mosfetPowered   = false;
uint32_t lastTrigMs      = 0;
uint32_t lastHeartbeatMs = 0;


// Persist monotonically increasing boot/wrap epoch in NVS flash to prevent AES-128-CCM Nonce Reuse across resets
void advanceNvsEpoch() {
    Preferences prefs;
    if (prefs.begin("cordon", false)) {
        uint32_t stored = prefs.getULong("epoch", 0);
        uint32_t nextEpoch = (rtcBootEpoch > stored ? rtcBootEpoch : stored) + 1;
        if (nextEpoch == 0) {
            nextEpoch = 1;
        }
        prefs.putULong("epoch", nextEpoch);
        prefs.end();
        rtcBootEpoch = nextEpoch;
    } else {
        rtcBootEpoch++;
        if (rtcBootEpoch == 0) rtcBootEpoch = 1;
    }
    rtcSeqNumber = 0;
    Serial.printf("[SENSOR] NVS AES-CCM epoch advanced to %lu\n", (unsigned long)rtcBootEpoch);
}


// Attempt 9-clock I2C bus recovery in case UART0 boot logs on GPIO21 hung magnetometer
void recoverI2CBus() {
    gpio_reset_pin((gpio_num_t)PIN_I2C_SDA);
    gpio_reset_pin((gpio_num_t)PIN_I2C_SCL);
    pinMode(PIN_I2C_SDA, INPUT_PULLUP);
    pinMode(PIN_I2C_SCL, INPUT_PULLUP);
    delay(2);

    if (digitalRead(PIN_I2C_SDA) == LOW) {
        pinMode(PIN_I2C_SCL, OUTPUT);
        for (int i = 0; i < 9; i++) {
            digitalWrite(PIN_I2C_SCL, LOW);
            delayMicroseconds(10);
            digitalWrite(PIN_I2C_SCL, HIGH);
            delayMicroseconds(10);
            if (digitalRead(PIN_I2C_SDA) == HIGH) {
                break;
            }
        }
        // Generate STOP condition
        pinMode(PIN_I2C_SDA, OUTPUT);
        digitalWrite(PIN_I2C_SDA, LOW);
        delayMicroseconds(10);
        digitalWrite(PIN_I2C_SCL, HIGH);
        delayMicroseconds(10);
        digitalWrite(PIN_I2C_SDA, HIGH);
        delayMicroseconds(10);

        pinMode(PIN_I2C_SDA, INPUT_PULLUP);
        pinMode(PIN_I2C_SCL, INPUT_PULLUP);
        delay(2);
    }
}


bool readMagnetometerQMC5883L(int16_t &x, int16_t &y, int16_t &z) {
    if (rtcMagType == MAG_QMC5883L) {
        uint32_t start = millis();
        bool ready = false;
        while (millis() - start < 20) {
            Wire.beginTransmission(QMC5883L_ADDR);
            Wire.write(0x06);
            if (Wire.endTransmission(false) == 0 && Wire.requestFrom((uint8_t)QMC5883L_ADDR, (uint8_t)1) == 1) {
                if (Wire.read() & 0x01) {
                    ready = true;
                    break;
                }
            }
            delay(1);
        }
        if (!ready) {
            return false;
        }

        Wire.beginTransmission(QMC5883L_ADDR);
        Wire.write(0x00);
        if (Wire.endTransmission(false) != 0) {
            return false;
        }
        if (Wire.requestFrom((uint8_t)QMC5883L_ADDR, (uint8_t)6) != 6) {
            return false;
        }

        uint8_t xLo = Wire.read();
        uint8_t xHi = Wire.read();
        uint8_t yLo = Wire.read();
        uint8_t yHi = Wire.read();
        uint8_t zLo = Wire.read();
        uint8_t zHi = Wire.read();

        x = (int16_t)((uint16_t)xLo | ((uint16_t)xHi << 8));
        y = (int16_t)((uint16_t)yLo | ((uint16_t)yHi << 8));
        z = (int16_t)((uint16_t)zLo | ((uint16_t)zHi << 8));
        return true;
    }

    if (rtcMagType == MAG_HMC5883L) {
        uint32_t start = millis();
        bool ready = false;
        while (millis() - start < 20) {
            Wire.beginTransmission(HMC5883L_ADDR);
            Wire.write(0x09);
            if (Wire.endTransmission(true) == 0 && Wire.requestFrom((uint8_t)HMC5883L_ADDR, (uint8_t)1) == 1) {
                if (Wire.read() & 0x01) {
                    ready = true;
                    break;
                }
            }
            delay(1);
        }
        if (!ready) {
            return false;
        }

        Wire.beginTransmission(HMC5883L_ADDR);
        Wire.write(0x03);
        if (Wire.endTransmission(true) != 0) {
            return false;
        }
        if (Wire.requestFrom((uint8_t)HMC5883L_ADDR, (uint8_t)6) != 6) {
            return false;
        }

        // HMC5883L outputs Big-Endian in X, Z, Y register order
        uint8_t xHi = Wire.read();
        uint8_t xLo = Wire.read();
        uint8_t zHi = Wire.read();
        uint8_t zLo = Wire.read();
        uint8_t yHi = Wire.read();
        uint8_t yLo = Wire.read();

        x = (int16_t)(((uint16_t)xHi << 8) | xLo);
        z = (int16_t)(((uint16_t)zHi << 8) | zLo);
        y = (int16_t)(((uint16_t)yHi << 8) | yLo);
        if (x == -1 && y == -1 && z == -1) {
            return false;
        }
        return true;
    }

    return false;
}


// Auto-detects both QMC5883L (0x0D) and HMC5883L (0x1E) GY-271 magnetometers
bool initMagnetometerQMC5883L() {
    Wire.end();
    recoverI2CBus();

    if (digitalRead(PIN_I2C_SDA) == LOW || digitalRead(PIN_I2C_SCL) == LOW) {
        Serial.printf("[SENSOR] I2C bus stuck (SDA=%d, SCL=%d)\n",
                      digitalRead(PIN_I2C_SDA), digitalRead(PIN_I2C_SCL));
        return false;
    }

    Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, 100000);
    Wire.setTimeOut(20);

    // 1. Try QMC5883L (0x0D)
    Wire.beginTransmission(QMC5883L_ADDR);
    if (Wire.endTransmission() == 0) {
        Wire.beginTransmission(QMC5883L_ADDR);
        Wire.write(0x0A);
        Wire.write(0x80);
        Wire.endTransmission();
        delay(10);

        Wire.beginTransmission(QMC5883L_ADDR);
        Wire.write(0x0B);
        Wire.write(0x01);
        if (Wire.endTransmission() != 0) return false;

        // Control Reg 1 (0x09): OSR=512 (00), RNG=+/-2G (00), ODR=200Hz (11), MODE=Continuous (01) => 0x0D
        Wire.beginTransmission(QMC5883L_ADDR);
        Wire.write(0x09);
        Wire.write(0x0D);
        if (Wire.endTransmission() != 0) return false;

        delay(15);
        if (rtcMagType != MAG_QMC5883L) {
            rtcMagCalibrated = false;
        }
        rtcMagType = MAG_QMC5883L;
        rtcMagLsbPerUt = 120.0f;
        return true;
    }

    // 2. Try HMC5883L (0x1E)
    Wire.beginTransmission(HMC5883L_ADDR);
    if (Wire.endTransmission() == 0) {
        // Config A (0x00): 8-sample avg, 75 Hz, normal measurement => 0x78
        Wire.beginTransmission(HMC5883L_ADDR);
        Wire.write(0x00);
        Wire.write(0x78);
        if (Wire.endTransmission() != 0) return false;

        // Config B (0x01): Gain +/-1.9 Ga (820 LSB/Ga = 8.2 LSB/uT) => 0x40
        Wire.beginTransmission(HMC5883L_ADDR);
        Wire.write(0x01);
        Wire.write(0x40);
        if (Wire.endTransmission() != 0) return false;

        // Mode (0x02): Continuous measurement => 0x00
        Wire.beginTransmission(HMC5883L_ADDR);
        Wire.write(0x02);
        Wire.write(0x00);
        if (Wire.endTransmission() != 0) return false;

        delay(20);
        if (rtcMagType != MAG_HMC5883L) {
            rtcMagCalibrated = false;
        }
        rtcMagType = MAG_HMC5883L;
        rtcMagLsbPerUt = 8.2f;
        int16_t dx = 0, dy = 0, dz = 0;
        readMagnetometerQMC5883L(dx, dy, dz);  // Discard first conversion
        delay(15);
        return true;
    }

    return false;
}


bool calibrateMagnetometer() {
    int32_t sumX = 0, sumY = 0, sumZ = 0;
    int validSamples = 0;

    for (int i = 0; i < 16; i++) {
        int16_t mx = 0, my = 0, mz = 0;
        if (readMagnetometerQMC5883L(mx, my, mz)) {
            if (rtcMagType == MAG_HMC5883L && (mx == -4096 || my == -4096 || mz == -4096)) {
                delay(15);
                continue;  // Ignore saturated HMC5883L sample during B0 baseline calibration
            }
            sumX += mx;
            sumY += my;
            sumZ += mz;
            validSamples++;
        }
        delay(15);
    }

    if (validSamples < 8) {
        return false;
    }

    rtcMagBaseXf = (float)sumX / (float)validSamples;
    rtcMagBaseYf = (float)sumY / (float)validSamples;
    rtcMagBaseZf = (float)sumZ / (float)validSamples;
    rtcMagBaseX  = (int16_t)lroundf(rtcMagBaseXf);
    rtcMagBaseY  = (int16_t)lroundf(rtcMagBaseYf);
    rtcMagBaseZ  = (int16_t)lroundf(rtcMagBaseZf);
    rtcMagCalibrated = true;
    Serial.printf("[SENSOR] %s cold-boot B0 calibrated (%d samples): base=(%d, %d, %d)\n",
                  (rtcMagType == MAG_HMC5883L) ? "HMC5883L" : "QMC5883L",
                  validSamples, rtcMagBaseX, rtcMagBaseY, rtcMagBaseZ);
    return true;
}


void powerOffSecondarySensorsTemp() {
    Wire.end();
    pinMode(PIN_I2C_SDA, INPUT);
    pinMode(PIN_I2C_SCL, INPUT);
    pinMode(PIN_RADAR_OUT, INPUT);
    digitalWrite(PIN_MOSFET_GATE, LOW);
    mosfetPowered = false;
    magOk = false;
}


// Silent Adaptive EMA background calibration for slow day/night thermal drift.
// Invoked ONLY during quiet hourly/periodic wakeups (never during PIR alarm).
void updateMagnetometerBackgroundEMA() {
    if (digitalRead(PIN_PIR_WAKEUP) == HIGH) {
        return;  // Abort immediately if thermal target is present
    }

    bool tempPowered = false;
    if (!mosfetPowered) {
        digitalWrite(PIN_MOSFET_GATE, HIGH);
        mosfetPowered = true;
        tempPowered = true;
        delay(QMC_ONLY_WARMUP_MS);
        magOk = initMagnetometerQMC5883L();
    } else if (!magOk) {
        magOk = initMagnetometerQMC5883L();
    }

    if (!magOk || digitalRead(PIN_PIR_WAKEUP) == HIGH) {
        if (tempPowered) {
            powerOffSecondarySensorsTemp();
        }
        return;
    }

    // If cold-boot calibration failed earlier, acquire clean B0 now while environment is quiet
    if (!rtcMagCalibrated) {
        calibrateMagnetometer();
        if (tempPowered) {
            powerOffSecondarySensorsTemp();
        }
        return;
    }

    int32_t sumX = 0, sumY = 0, sumZ = 0;
    int16_t minX = 32767, maxX = -32768;
    int16_t minY = 32767, maxY = -32768;
    int16_t minZ = 32767, maxZ = -32768;
    int valid = 0;

    for (int i = 0; i < 8; i++) {
        if (digitalRead(PIN_PIR_WAKEUP) == HIGH) {
            valid = 0;
            break;
        }
        int16_t mx = 0, my = 0, mz = 0;
        if (readMagnetometerQMC5883L(mx, my, mz)) {
            sumX += mx; sumY += my; sumZ += mz;
            if (mx < minX) minX = mx;
            if (mx > maxX) maxX = mx;
            if (my < minY) minY = my;
            if (my > maxY) maxY = my;
            if (mz < minZ) minZ = mz;
            if (mz > maxZ) maxZ = mz;
            valid++;
        }
        delay(15);
    }

    if (valid >= 6 && digitalRead(PIN_PIR_WAKEUP) == LOW) {
        float avgX = (float)sumX / (float)valid;
        float avgY = (float)sumY / (float)valid;
        float avgZ = (float)sumZ / (float)valid;

        float spreadX = (float)(maxX - minX);
        float spreadY = (float)(maxY - minY);
        float spreadZ = (float)(maxZ - minZ);
        float maxSpreadUt = fmaxf(spreadX, fmaxf(spreadY, spreadZ)) / rtcMagLsbPerUt;

        float dx = avgX - rtcMagBaseXf;
        float dy = avgY - rtcMagBaseYf;
        float dz = avgZ - rtcMagBaseZf;
        float deltaUt = sqrtf(dx * dx + dy * dy + dz * dz) / rtcMagLsbPerUt;

        if (deltaUt < EMA_MAX_DELTA_UT && maxSpreadUt < EMA_MAX_SPREAD_UT) {
            rtcMagBaseXf = (1.0f - EMA_ALPHA) * rtcMagBaseXf + EMA_ALPHA * avgX;
            rtcMagBaseYf = (1.0f - EMA_ALPHA) * rtcMagBaseYf + EMA_ALPHA * avgY;
            rtcMagBaseZf = (1.0f - EMA_ALPHA) * rtcMagBaseZf + EMA_ALPHA * avgZ;
            rtcMagBaseX  = (int16_t)lroundf(rtcMagBaseXf);
            rtcMagBaseY  = (int16_t)lroundf(rtcMagBaseYf);
            rtcMagBaseZ  = (int16_t)lroundf(rtcMagBaseZf);
            Serial.printf("[SENSOR] Quiet EMA B0 updated (delta=%.2f uT, spread=%.2f uT): base=(%d, %d, %d)\n",
                          deltaUt, maxSpreadUt, rtcMagBaseX, rtcMagBaseY, rtcMagBaseZ);
        } else {
            Serial.printf("[SENSOR] Quiet EMA skipped (delta=%.2f uT, spread=%.2f uT)\n", deltaUt, maxSpreadUt);
        }
    }

    if (tempPowered) {
        powerOffSecondarySensorsTemp();
    }
}


bool initRadioCC1101() {
    pinMode(PIN_CC1101_CS, OUTPUT);
    digitalWrite(PIN_CC1101_CS, HIGH);
    delay(5);

    SPI.begin(PIN_CC1101_SCK, PIN_CC1101_MISO, PIN_CC1101_MOSI, PIN_CC1101_CS);
    radio.reset();
    delay(15);

    int state = radio.begin(CORDON_RF_FREQ_MHZ,
                            CORDON_RF_BITRATE_KBPS,
                            CORDON_RF_DEV_KHZ,
                            CORDON_RF_RXBW_KHZ,
                            CORDON_RF_POWER_DBM,
                            CORDON_PREAMBLE_BITS);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[SENSOR] CC1101 begin error: %d\n", state);
        return false;
    }

    // Override RadioLib 6.6.0 default PQT with PQT=2 (8-bit threshold) for 96-bit FHSS preamble
    state = radio.setPreambleLength(CORDON_PREAMBLE_BITS, CORDON_PQT_BITS);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[SENSOR] CC1101 setPreambleLength error: %d\n", state);
        return false;
    }

    state = radio.setSyncWord(CORDON_SYNC_WORD_H, CORDON_SYNC_WORD_L);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[SENSOR] CC1101 setSyncWord error: %d\n", state);
        return false;
    }

    state = radio.setCrcFiltering(false);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[SENSOR] CC1101 setCrcFiltering error: %d\n", state);
        return false;
    }

    state = radio.fixedPacketLengthMode(sizeof(CordonPacket));
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[SENSOR] CC1101 fixedPacketLengthMode error: %d\n", state);
        return false;
    }

#if CORDON_FHSS_ENABLE
    // Per-channel TI DN025 VCO calibration across all 4 LPD433 FHSS sub-channels
    cc1101ConfigureFastFhssCal(true);
    cc1101CalibrateAllChannels();
#endif
    return true;
}


// Select a clean LPD433 sub-channel via Listen-Before-Talk RSSI check (Adaptive FHSS)
uint8_t selectCleanFhssChannel(uint8_t startCh, int8_t avoidCh = -1) {
#if !CORDON_FHSS_ENABLE
    (void)startCh;
    (void)avoidCh;
    return 2;  // Nominal 433.92 MHz
#else
    uint8_t bestCh = startCh % CORDON_FHSS_CHANNELS;
    float   bestRssi = 0.0f;

    for (uint8_t offset = 0; offset < CORDON_FHSS_CHANNELS; offset++) {
        uint8_t ch = (startCh + offset) % CORDON_FHSS_CHANNELS;
        if (avoidCh >= 0 && ch == (uint8_t)avoidCh && CORDON_FHSS_CHANNELS > 1) {
            continue;
        }
        cc1101FastHopRx(ch);
        delayMicroseconds(2000);  // Exact 2.0 ms dwell for fast synth settle + RSSI settling
        float rssi = cc1101ReadLiveRssiDbm();
        cc1101Strobe(0x36);  // SIDLE

        if (rssi < CORDON_CCA_THRESHOLD_DBM) {
            return ch;
        }
        if (bestRssi == 0.0f || rssi < bestRssi) {
            bestRssi = rssi;
            bestCh = ch;
        }
    }
    return bestCh;
#endif
}


bool sendCordonPacket(uint8_t msgType, uint8_t flags) {
    if (rtcBootEpoch == 0) {
        advanceNvsEpoch();
    }
    if (rtcSeqNumber == 0xFFFF) {
        // Prevent 16-bit sequence wrap / Nonce Reuse by advancing persistent NVS epoch
        advanceNvsEpoch();
    }
    rtcSeqNumber++;

    CordonPayload plain;
    plain.msg_type     = msgType;
    plain.sensor_flags = flags;
    plain.battery_mv   = 3950;  // Reserved protocol field (no external ADC divider on current board)

    CordonPacket packet;
    if (!cordonEncryptPacket(SENSOR_NODE_ID, rtcBootEpoch, rtcSeqNumber, plain, packet)) {
        Serial.println("[SENSOR] AES-128-CCM encryption FAILED");
        return false;
    }

    if (!radioReady) {
        radioReady = initRadioCC1101();
    }
    if (!radioReady) {
        Serial.println("[SENSOR] CC1101 init FAILED -> check SPI wires (4,5,6,7) and VCC/GND");
        return false;
    }

    bool anyOk = false;
    int8_t firstCh = -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        uint8_t startCh = (uint8_t)((rtcSeqNumber + attempt) % CORDON_FHSS_CHANNELS);
        uint8_t txCh = selectCleanFhssChannel(startCh, firstCh);
        if (attempt == 0) {
            firstCh = (int8_t)txCh;
        }

        cc1101FastSetFreqIdle(txCh);
        int state = radio.startTransmit(reinterpret_cast<uint8_t*>(&packet), sizeof(CordonPacket));
        bool txDone = false;
        if (state == RADIOLIB_ERR_NONE) {
            txDone = cc1101WaitTxIdle(150);
            radio.finishTransmit();
            if (txDone) {
                anyOk = true;
            }
        } else {
            radio.standby();
        }
        Serial.printf("[SENSOR] TX CCM burst %d/2 | ch=%u (%.2f MHz) | epoch=%lu | seq=%u | type=%u | flags=0x%02X | ok=%d\n",
                      attempt + 1, txCh, CORDON_FHSS_FREQS[txCh], (unsigned long)rtcBootEpoch,
                      packet.seq_number, msgType, flags, txDone ? 1 : 0);
        if (attempt == 0) {
            delay(60);
        }
    }

    radio.standby();
    return anyOk;
}


void powerOnSecondarySensors() {
    if (!mosfetPowered) {
        digitalWrite(PIN_MOSFET_GATE, HIGH);
        mosfetPowered = true;
        delay(RCWL_WARMUP_MS);
        magOk = initMagnetometerQMC5883L();
        if (magOk && !rtcMagCalibrated) {
            calibrateMagnetometer();
        }
    } else if (!magOk) {
        magOk = initMagnetometerQMC5883L();
        if (magOk && !rtcMagCalibrated) {
            calibrateMagnetometer();
        }
    }
}


void handlePirTrigger() {
    digitalWrite(PIN_STATUS_LED, LOW);
    powerOnSecondarySensors();

    uint16_t radarHits     = 0;
    float    maxMagDeltaUt = 0.0f;

    uint32_t startMs = millis();
    while (millis() - startMs < VERIFY_WINDOW_MS) {
        if (digitalRead(PIN_RADAR_OUT) == HIGH) {
            radarHits++;
        }

        if (magOk && rtcMagCalibrated) {
            int16_t mx = 0, my = 0, mz = 0;
            if (readMagnetometerQMC5883L(mx, my, mz)) {
                float dx = (float)(mx - rtcMagBaseX);
                float dy = (float)(my - rtcMagBaseY);
                float dz = (float)(mz - rtcMagBaseZ);
                float deltaUt = sqrtf(dx * dx + dy * dy + dz * dz) / rtcMagLsbPerUt;
                if (deltaUt > maxMagDeltaUt) {
                    maxMagDeltaUt = deltaUt;
                }
            }
        }
        delay(SAMPLE_INTERVAL_MS);
    }

    bool radarConfirmed  = (radarHits >= 1);
    bool metalDetected   = (maxMagDeltaUt >= METAL_DELTA_THRESHOLD_UT);
    bool vehicleDetected = (maxMagDeltaUt >= VEHICLE_DELTA_THRESHOLD_UT) && (radarHits >= 2);

    Serial.printf("[SENSOR] Fusion result: radarHits=%u | maxMagDelta=%.1f uT | magOk=%d\n",
                  radarHits, maxMagDeltaUt, magOk ? 1 : 0);

#if FILTER_FALSE_ALARMS
    if (!radarConfirmed && !metalDetected) {
        Serial.println("[SENSOR] False PIR trigger filtered -> maintaining radio silence");
        digitalWrite(PIN_STATUS_LED, HIGH);
        return;
    }
#endif

    uint8_t flags = FLAG_SEISMIC;
    if (radarConfirmed)  flags |= FLAG_RADAR;
    if (metalDetected)   flags |= FLAG_METAL;
    if (vehicleDetected) flags |= FLAG_VEHICLE;

    sendCordonPacket(MSG_ALARM, flags);
    digitalWrite(PIN_STATUS_LED, HIGH);
}


void enterDeepSleep() {
    // Wait for AM312 PIR pulse to go LOW before arming level-triggered HIGH wakeup
    uint32_t waitStart = millis();
    while (digitalRead(PIN_PIR_WAKEUP) == HIGH && (millis() - waitStart < 5000)) {
        delay(50);
    }

    // Put CC1101 into true 0.2 uA SPWD sleep and hold CSn HIGH so floating GPIO7 cannot wake CC1101 (1.7 mA)
    if (radioReady) {
        radio.standby();
        cc1101EnterPowerDown();
    }
    pinMode(PIN_CC1101_CS, OUTPUT);
    digitalWrite(PIN_CC1101_CS, HIGH);
    gpio_hold_en((gpio_num_t)PIN_CC1101_CS);

    // Release I2C & radar lines to prevent back-feeding through 2N7000 low-side switch
    powerOffSecondarySensorsTemp();
    gpio_hold_en((gpio_num_t)PIN_MOSFET_GATE);
    gpio_deep_sleep_hold_en();

    digitalWrite(PIN_STATUS_LED, HIGH);

    esp_deep_sleep_enable_gpio_wakeup(1ULL << PIN_PIR_WAKEUP, ESP_GPIO_WAKEUP_GPIO_HIGH);
    esp_sleep_enable_timer_wakeup(SLEEP_HEARTBEAT_US);
    Serial.println("[SENSOR] Entering Deep Sleep...");
    Serial.flush();
    esp_deep_sleep_start();
}


void setup() {
    // Configure output levels BEFORE releasing deep-sleep hold to avoid glitches on GPIO2 (MOSFET) & GPIO7 (CC1101 CSn)
    pinMode(PIN_MOSFET_GATE, OUTPUT);
    digitalWrite(PIN_MOSFET_GATE, LOW);
    mosfetPowered = false;

    pinMode(PIN_CC1101_CS, OUTPUT);
    digitalWrite(PIN_CC1101_CS, HIGH);

    gpio_deep_sleep_hold_dis();
    gpio_hold_dis((gpio_num_t)PIN_MOSFET_GATE);
    gpio_hold_dis((gpio_num_t)PIN_CC1101_CS);

    pinMode(PIN_STATUS_LED, OUTPUT);
    digitalWrite(PIN_STATUS_LED, HIGH);

    pinMode(PIN_PIR_WAKEUP, INPUT);
    pinMode(PIN_RADAR_OUT, INPUT);

    Serial.begin(115200);
    Serial.setTxTimeoutMs(10);  // Avoid HWCDC blocking when unplugged and prevent tries=0 underflow in HWCDC::write()

    esp_sleep_wakeup_cause_t wakeCause = esp_sleep_get_wakeup_cause();
    if (wakeCause == ESP_SLEEP_WAKEUP_UNDEFINED) {
        delay(500);
        advanceNvsEpoch();
        Serial.printf("[SENSOR] Node #%d cold boot (deep_sleep=%d, filter=%d, fhss=%d, epoch=%lu)\n",
                      SENSOR_NODE_ID, SENSOR_DEEP_SLEEP, FILTER_FALSE_ALARMS,
                      CORDON_FHSS_ENABLE, (unsigned long)rtcBootEpoch);
    }

#if SENSOR_DEEP_SLEEP
    // Lazy CC1101 init inside sendCordonPacket() keeps CC1101 in 0.2 uA SPWD during filtered false PIR alarms
    if (wakeCause == ESP_SLEEP_WAKEUP_GPIO) {
        handlePirTrigger();
    } else if (wakeCause == ESP_SLEEP_WAKEUP_TIMER) {
        // Quiet hourly wakeup: adapt B0 to slow thermal drift (only if calm) then send HEARTBEAT
        updateMagnetometerBackgroundEMA();
        sendCordonPacket(MSG_HEARTBEAT, 0);
        // Do not miss a real intruder if PIR fired during the brief hourly wakeup
        if (digitalRead(PIN_PIR_WAKEUP) == HIGH) {
            handlePirTrigger();
        }
    } else {
        // Cold boot: calibrate B0 BEFORE any alarm and report node online via HEARTBEAT
        powerOnSecondarySensors();
        sendCordonPacket(MSG_HEARTBEAT, 0);
    }
    enterDeepSleep();
#else
    // Active USB bench mode: init radio upfront, keep secondary sensors warm, calibrate B0, send HEARTBEAT
    radioReady = initRadioCC1101();
    powerOnSecondarySensors();
    sendCordonPacket(MSG_HEARTBEAT, 0);
    lastTrigMs = millis();
    lastHeartbeatMs = millis();
    Serial.println("[SENSOR] Ready (AES-128-CCM + Adaptive FHSS + Quiet EMA). Waiting for PIR trigger...");
#endif
}


void loop() {
    uint32_t now = millis();

    if (digitalRead(PIN_PIR_WAKEUP) == HIGH && (now - lastTrigMs >= TRIGGER_COOLDOWN_MS)) {
        handlePirTrigger();
        lastTrigMs = millis();

        uint32_t waitStart = millis();
        while (digitalRead(PIN_PIR_WAKEUP) == HIGH && (millis() - waitStart < 3000)) {
            delay(50);
        }
    }

    if (now - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS) {
        lastHeartbeatMs = now;
        if (digitalRead(PIN_PIR_WAKEUP) == LOW && (now - lastTrigMs >= 15000)) {
            updateMagnetometerBackgroundEMA();
        }
        sendCordonPacket(MSG_HEARTBEAT, 0);
    }

    delay(40);
}
