#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// CC1101 SPI & IRQ pins (ESP32-C3 SuperMini soldered pinout)
#define PIN_CC1101_CS      7
#define PIN_CC1101_SCK     4
#define PIN_CC1101_MOSI    6
#define PIN_CC1101_MISO    5
#define PIN_CC1101_GDO0    3
#define PIN_CC1101_GDO2    (-1)

// Sensor peripheral pins
#define PIN_PIR_WAKEUP     1   // RTC GPIO (valid for ESP32-C3 deep-sleep wakeup)
#define PIN_MOSFET_GATE    2   // NOTE: ESP32-C3 boot strapping pin (must be HIGH at reset; avoid strong pull-down)
#define PIN_RADAR_OUT      0
#define PIN_I2C_SDA        20  // NOTE: shared with UART0 RX; 9-clock recovery runs before Wire.begin()
#define PIN_I2C_SCL        21  // NOTE: shared with UART0 TX (ROM boot log)

#define PIN_STATUS_LED     8

// Shared RF & Adaptive FHSS (ППРЧ) parameters — strictly legal LPD433 (433.05..434.79 MHz, <= +10 dBm ERP)
#define CORDON_RF_FREQ_MHZ      433.92f
#define CORDON_RF_BITRATE_KBPS  4.8f
#define CORDON_RF_DEV_KHZ       25.0f
#define CORDON_RF_RXBW_KHZ      135.0f
#define CORDON_RF_POWER_DBM     10

// 128-bit (16 B) preamble = 26.67 ms at 4.8 kbps (guarantees GPS-free async 4-channel FHSS lock; 14 B frame airtime ~53.3 ms)
#define CORDON_PREAMBLE_BITS    128
#define CORDON_PQT_BITS         8     // PQT = 8 / 4 = 2 (8 valid preamble bits = 1.67 ms -> asserts ~2.7 ms << 5.0 ms dwell, 16x lower EMI false-hold)
#define CORDON_SYNC_WORD_H      0xC0
#define CORDON_SYNC_WORD_L      0x26

#ifndef CORDON_FHSS_ENABLE
#define CORDON_FHSS_ENABLE      1
#endif

#define CORDON_FHSS_CHANNELS        4
// Fast-hop dwell = 5.0 ms (micros()-timed, ~130 us synth settle with per-channel DN025 FSCAL table):
//   4 ch * 5.15 ms = 20.6 ms full scan cycle < 24.8 ms capture window of 26.7 ms preamble!
#define CORDON_FHSS_DWELL_US        5000UL
#define CORDON_FHSS_PQT_HOLD_US     3500UL   // Rolling hold while PQT_REACHED is live
#define CORDON_FHSS_PQT_MAX_US      32000UL  // Max total dwell waiting for SFD (> 26.7 ms preamble)
#define CORDON_FHSS_SFD_LOCK_US     42000UL  // Unconditional lock once 16-bit Sync Word (SFD) confirmed (14 B = 23.3 ms)
#define CORDON_FHSS_PQT_MIN_RSSI    (-102.0f)
#define CORDON_CCA_THRESHOLD_DBM    (-83.0f)

// 4 LPD433 sub-channels spaced 250 kHz apart (> 135 kHz RxBW) inside 433.05..434.79 MHz (total span 750 kHz = 0.17%)
static constexpr float CORDON_FHSS_FREQS[CORDON_FHSS_CHANNELS] = {
    433.42f,
    433.67f,
    433.92f,
    434.17f
};

// Compile-time 24-bit CC1101 FREQ register words: FRF = round(f_MHz * 2^16 / 26.0)
constexpr uint32_t cc1101CalcFrf(float freqMhz) {
    return static_cast<uint32_t>((static_cast<double>(freqMhz) * 65536.0 / 26.0) + 0.5);
}

static constexpr uint32_t CORDON_FHSS_FRF[CORDON_FHSS_CHANNELS] = {
    cc1101CalcFrf(CORDON_FHSS_FREQS[0]),
    cc1101CalcFrf(CORDON_FHSS_FREQS[1]),
    cc1101CalcFrf(CORDON_FHSS_FREQS[2]),
    cc1101CalcFrf(CORDON_FHSS_FREQS[3])
};

#ifndef CORDON_MAX_HOPS
#define CORDON_MAX_HOPS         6
#endif

#define DEDUP_BUFFER_SIZE       16
#define CORDON_DEDUP_WINDOW_MS  5000

// AES-128-CCM (NIST SP 800-38C) parameters: 13 B nonce (L=2), 4 B MIC tag (M=4), 3 B AAD (ID+SEQ)
#define CORDON_CCM_NONCE_LEN    13
#define CORDON_CCM_AAD_LEN      3
#define CORDON_CCM_MIC_LEN      4
#define CORDON_EPOCH_WINDOW     32

enum MessageType : uint8_t {
    MSG_HEARTBEAT = 0x01,
    MSG_ALARM     = 0x02,
    MSG_TAMPER    = 0x03
};

enum SensorFlags : uint8_t {
    FLAG_SEISMIC = 1 << 0,  // 0x01: PIR AM312 trigger
    FLAG_RADAR   = 1 << 1,  // 0x02: RCWL-0516 Doppler motion confirmed
    FLAG_METAL   = 1 << 2,  // 0x04: QMC5883L ferromagnetic anomaly (armed / equipment)
    FLAG_TAMPER  = 1 << 3,  // 0x08: Enclosure tamper
    FLAG_VEHICLE = 1 << 4   // 0x10: High magnetic anomaly + motion (vehicle)
};

// Plaintext 4-byte payload encrypted in-place via AES-128-CCM
struct __attribute__((packed)) CordonPayload {
    uint8_t  msg_type;
    uint8_t  sensor_flags;
    uint16_t battery_mv;
};

static_assert(sizeof(CordonPayload) == 4, "CordonPayload must be 4 bytes packed");

// 14-byte over-the-air frame (RF Sync 0xC026 is hardware prefix):
//   [ID + SEQ (3 B AAD)] | [Encrypted TYPE/FLAGS/BAT (4 B)] | [Open HOPS (1 B)] | [MIC (4 B)] | [CRC-16 (2 B)]
struct __attribute__((packed)) CordonPacket {
    uint8_t  node_id;
    uint16_t seq_number;
    uint8_t  payload[sizeof(CordonPayload)];
    uint8_t  hops;
    uint8_t  mic[CORDON_CCM_MIC_LEN];
    uint16_t crc;
};

static_assert(sizeof(CordonPacket) == 14, "CordonPacket must remain 14 bytes packed");

inline uint16_t calcCordonCRC(const CordonPacket& pkt) {
    const uint8_t* data = reinterpret_cast<const uint8_t*>(&pkt);
    const size_t len = sizeof(CordonPacket) - sizeof(uint16_t);
    uint16_t crc = 0xFFFF;

    for (size_t i = 0; i < len; i++) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (uint8_t bit = 0; bit < 8; bit++) {
            if (crc & 0x8000) {
                crc = (crc << 1) ^ 0x1021;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

// Hardware-accelerated AES-128-CCM (excluded from zero-trust repeaters via CORDON_NO_CRYPTO_KEY)
#if defined(ESP32) && !defined(CORDON_NO_CRYPTO_KEY)
#include "mbedtls/ccm.h"

// 128-bit Pre-Shared Network Key (override per deployment via build flags / secrets header)
static constexpr uint8_t CORDON_AES_KEY[16] = {
    0x43, 0x4F, 0x52, 0x44, 0x4F, 0x4E, 0x2D, 0x4D,
    0x41, 0x4E, 0x2D, 0x32, 0x30, 0x32, 0x36, 0xA5
};

inline void cordonBuildNonce(uint8_t nodeId, uint32_t epoch, uint16_t seqNum, uint8_t nonce[CORDON_CCM_NONCE_LEN]) {
    nonce[0]  = nodeId;
    nonce[1]  = static_cast<uint8_t>(epoch & 0xFF);
    nonce[2]  = static_cast<uint8_t>((epoch >> 8) & 0xFF);
    nonce[3]  = static_cast<uint8_t>((epoch >> 16) & 0xFF);
    nonce[4]  = static_cast<uint8_t>((epoch >> 24) & 0xFF);
    nonce[5]  = static_cast<uint8_t>(seqNum & 0xFF);
    nonce[6]  = static_cast<uint8_t>((seqNum >> 8) & 0xFF);
    nonce[7]  = 'C';
    nonce[8]  = 'R';
    nonce[9]  = 'D';
    nonce[10] = 'N';
    nonce[11] = '2';
    nonce[12] = '6';
}

inline void cordonBuildAAD(uint8_t nodeId, uint16_t seqNum, uint8_t aad[CORDON_CCM_AAD_LEN]) {
    aad[0] = nodeId;
    aad[1] = static_cast<uint8_t>(seqNum & 0xFF);
    aad[2] = static_cast<uint8_t>((seqNum >> 8) & 0xFF);
}

inline bool cordonEncryptPacket(uint8_t nodeId, uint32_t epoch, uint16_t seqNum,
                                const CordonPayload& plain, CordonPacket& outPkt) {
    outPkt.node_id    = nodeId;
    outPkt.seq_number = seqNum;
    outPkt.hops       = 0;

    uint8_t nonce[CORDON_CCM_NONCE_LEN];
    uint8_t aad[CORDON_CCM_AAD_LEN];
    cordonBuildNonce(nodeId, epoch, seqNum, nonce);
    cordonBuildAAD(nodeId, seqNum, aad);

    mbedtls_ccm_context ctx;
    mbedtls_ccm_init(&ctx);
    int rc = mbedtls_ccm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, CORDON_AES_KEY, 128);
    if (rc == 0) {
        rc = mbedtls_ccm_encrypt_and_tag(
            &ctx,
            sizeof(CordonPayload),
            nonce, CORDON_CCM_NONCE_LEN,
            aad, CORDON_CCM_AAD_LEN,
            reinterpret_cast<const uint8_t*>(&plain),
            outPkt.payload,
            outPkt.mic,
            CORDON_CCM_MIC_LEN
        );
    }
    mbedtls_ccm_free(&ctx);

    if (rc != 0) {
        return false;
    }
    outPkt.crc = calcCordonCRC(outPkt);
    return true;
}

inline bool cordonDecryptPacket(const CordonPacket& pkt, uint32_t candidateEpoch, CordonPayload& outPlain) {
    uint8_t nonce[CORDON_CCM_NONCE_LEN];
    uint8_t aad[CORDON_CCM_AAD_LEN];
    cordonBuildNonce(pkt.node_id, candidateEpoch, pkt.seq_number, nonce);
    cordonBuildAAD(pkt.node_id, pkt.seq_number, aad);

    mbedtls_ccm_context ctx;
    mbedtls_ccm_init(&ctx);
    int rc = mbedtls_ccm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, CORDON_AES_KEY, 128);
    if (rc == 0) {
        rc = mbedtls_ccm_auth_decrypt(
            &ctx,
            sizeof(CordonPayload),
            nonce, CORDON_CCM_NONCE_LEN,
            aad, CORDON_CCM_AAD_LEN,
            pkt.payload,
            reinterpret_cast<uint8_t*>(&outPlain),
            pkt.mic,
            CORDON_CCM_MIC_LEN
        );
    }
    mbedtls_ccm_free(&ctx);
    return (rc == 0);
}
#endif  // ESP32 && !CORDON_NO_CRYPTO_KEY

#ifdef ARDUINO
#include <Arduino.h>
#include <SPI.h>

inline void cc1101WaitMisoLow() {
    uint32_t t0 = micros();
    while (digitalRead(PIN_CC1101_MISO) == HIGH && (micros() - t0 < 2000)) {}
}

inline void cc1101Strobe(uint8_t strobeCmd, uint8_t csPin = PIN_CC1101_CS) {
    SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));
    digitalWrite(csPin, LOW);
    cc1101WaitMisoLow();
    SPI.transfer(strobeCmd);
    digitalWrite(csPin, HIGH);
    SPI.endTransaction();
}

inline uint8_t cc1101ReadConfigReg(uint8_t regAddr, uint8_t csPin = PIN_CC1101_CS) {
    SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));
    digitalWrite(csPin, LOW);
    cc1101WaitMisoLow();
    SPI.transfer(static_cast<uint8_t>(0x80 | (regAddr & 0x3F)));
    uint8_t val = SPI.transfer(0x00);
    digitalWrite(csPin, HIGH);
    SPI.endTransaction();
    return val;
}

inline void cc1101WriteConfigReg(uint8_t regAddr, uint8_t val, uint8_t csPin = PIN_CC1101_CS) {
    SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));
    digitalWrite(csPin, LOW);
    cc1101WaitMisoLow();
    SPI.transfer(static_cast<uint8_t>(regAddr & 0x3F));
    SPI.transfer(val);
    digitalWrite(csPin, HIGH);
    SPI.endTransaction();
}

// Read CC1101 status register (0x30..0x3D) with TI SWRZ020E errata workaround (two matching consecutive reads)
inline uint8_t cc1101ReadStatusReg(uint8_t regAddr, uint8_t csPin = PIN_CC1101_CS) {
    uint8_t prev = 0x00;
    uint8_t curr = 0x00;
    const uint8_t cmd = static_cast<uint8_t>(0xC0 | (regAddr & 0x3F));
    for (int attempt = 0; attempt < 4; attempt++) {
        SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));
        digitalWrite(csPin, LOW);
        cc1101WaitMisoLow();
        SPI.transfer(cmd);
        curr = SPI.transfer(0x00);
        digitalWrite(csPin, HIGH);
        SPI.endTransaction();
        if (attempt > 0 && curr == prev) {
            return curr;
        }
        prev = curr;
        delayMicroseconds(30);
    }
    return curr;
}

// MARCSTATE (0x35)
inline uint8_t cc1101ReadMarcState(uint8_t csPin = PIN_CC1101_CS) {
    return cc1101ReadStatusReg(0x35, csPin) & 0x1F;
}

// RXBYTES (0x3B): bits[6:0] = number of bytes currently in RX FIFO
inline uint8_t cc1101ReadRxBytes(uint8_t csPin = PIN_CC1101_CS) {
    return cc1101ReadStatusReg(0x3B, csPin) & 0x7F;
}

// PKTSTATUS (0x38): bit6=CS, bit5=PQT_REACHED, bit4=CCA, bit3=SFD
inline uint8_t cc1101ReadPktStatus(uint8_t csPin = PIN_CC1101_CS) {
    return cc1101ReadStatusReg(0x38, csPin);
}

// Live instantaneous RSSI from status register 0x34 (unlike RadioLib getRSSI() which returns last-packet RSSI)
inline float cc1101ReadLiveRssiDbm(uint8_t csPin = PIN_CC1101_CS) {
    uint8_t raw = cc1101ReadStatusReg(0x34, csPin);
    float signedVal = (raw >= 128) ? (static_cast<float>(raw) - 256.0f) : static_cast<float>(raw);
    return (signedVal / 2.0f) - 74.0f;
}

// Configure MCSM0.FS_AUTOCAL: manual calibration (00) enables ~90-150 us fast FHSS channel switching across 750 kHz span
inline void cc1101ConfigureFastFhssCal(bool fastManualCal, uint8_t csPin = PIN_CC1101_CS) {
    uint8_t mcsm0 = cc1101ReadConfigReg(0x18, csPin);
    mcsm0 &= static_cast<uint8_t>(~0x30);  // clear FS_AUTOCAL bits [5:4]
    if (!fastManualCal) {
        mcsm0 |= 0x10;  // FS_AUTOCAL_IDLE_TO_RXTX
    }
    cc1101WriteConfigReg(0x18, mcsm0, csPin);
}

// Per-channel TI DN025 VCO calibration cache (FSCAL3, FSCAL2, FSCAL1) for 100% PLL lock across all 4 FHSS channels
inline uint8_t (*cc1101FsCalTable())[3] {
    static uint8_t table[CORDON_FHSS_CHANNELS][3] = {};
    return table;
}

inline bool& cc1101FsCalValid() {
    static bool valid = false;
    return valid;
}

// Perform explicit frequency synthesizer calibration (SCAL 0x33) on one channel (~720 us)
inline void cc1101CalibrateSynth(uint8_t ch = 2, uint8_t csPin = PIN_CC1101_CS) {
    const uint8_t idx = ch % CORDON_FHSS_CHANNELS;
    const uint32_t frf = CORDON_FHSS_FRF[idx];
    cc1101Strobe(0x36, csPin);  // SIDLE
    SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));
    digitalWrite(csPin, LOW);
    cc1101WaitMisoLow();
    SPI.transfer(0x40 | 0x0D);  // BURST WRITE FREQ2..FREQ0
    SPI.transfer(static_cast<uint8_t>((frf >> 16) & 0xFF));
    SPI.transfer(static_cast<uint8_t>((frf >> 8) & 0xFF));
    SPI.transfer(static_cast<uint8_t>(frf & 0xFF));
    digitalWrite(csPin, HIGH);
    SPI.endTransaction();

    cc1101Strobe(0x33, csPin);  // SCAL (~720 us)
    uint32_t startUs = micros();
    while (micros() - startUs < 2500UL) {
        if (cc1101ReadMarcState(csPin) == 0x01) {  // IDLE
            break;
        }
        delayMicroseconds(50);
    }
}

// Calibrate ALL 4 FHSS sub-channels once (~3 ms total) and cache FSCAL3..1 per TI DN025
inline void cc1101CalibrateAllChannels(uint8_t csPin = PIN_CC1101_CS) {
    uint8_t (*cal)[3] = cc1101FsCalTable();
    for (uint8_t ch = 0; ch < CORDON_FHSS_CHANNELS; ch++) {
        cc1101CalibrateSynth(ch, csPin);
        // Clear FSCAL3[5:4] (CHP_CURR_CAL_EN) per TI DN025 when reusing cached calibration values
        cal[ch][0] = static_cast<uint8_t>(cc1101ReadConfigReg(0x23, csPin) & 0xCF);
        cal[ch][1] = cc1101ReadConfigReg(0x24, csPin);
        cal[ch][2] = cc1101ReadConfigReg(0x25, csPin);
    }
    cc1101FsCalValid() = true;
}

// Zero-allocation fast FHSS channel hop into RX (~60 us SPI + ~90-150 us synth lock with exact per-channel FSCAL3..1)
inline void cc1101FastHopRx(uint8_t ch, uint8_t csPin = PIN_CC1101_CS) {
    const uint8_t idx = ch % CORDON_FHSS_CHANNELS;
    const uint32_t frf = CORDON_FHSS_FRF[idx];
    SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));

    // SIDLE
    digitalWrite(csPin, LOW);
    cc1101WaitMisoLow();
    SPI.transfer(0x36);
    digitalWrite(csPin, HIGH);
    delayMicroseconds(5);

    // Burst write FREQ2, FREQ1, FREQ0 (0x0D..0x0F)
    digitalWrite(csPin, LOW);
    cc1101WaitMisoLow();
    SPI.transfer(0x40 | 0x0D);
    SPI.transfer(static_cast<uint8_t>((frf >> 16) & 0xFF));
    SPI.transfer(static_cast<uint8_t>((frf >> 8) & 0xFF));
    SPI.transfer(static_cast<uint8_t>(frf & 0xFF));
    digitalWrite(csPin, HIGH);
    delayMicroseconds(5);

    // Restore pre-calibrated FSCAL3..1 (0x23..0x25) for this exact sub-channel (TI DN025)
    if (cc1101FsCalValid()) {
        uint8_t (*cal)[3] = cc1101FsCalTable();
        digitalWrite(csPin, LOW);
        cc1101WaitMisoLow();
        SPI.transfer(0x40 | 0x23);
        SPI.transfer(cal[idx][0]);
        SPI.transfer(cal[idx][1]);
        SPI.transfer(cal[idx][2]);
        digitalWrite(csPin, HIGH);
        delayMicroseconds(5);
    }

    // SFRX (flush any stale noise bytes)
    digitalWrite(csPin, LOW);
    cc1101WaitMisoLow();
    SPI.transfer(0x3A);
    digitalWrite(csPin, HIGH);
    delayMicroseconds(5);

    // SRX (start receiving on new sub-channel)
    digitalWrite(csPin, LOW);
    cc1101WaitMisoLow();
    SPI.transfer(0x34);
    digitalWrite(csPin, HIGH);

    SPI.endTransaction();
}

// Channel set + explicit SCAL (~720 us) before TX so transmitter PLL is 100% locked on exact sub-channel
inline void cc1101FastSetFreqIdle(uint8_t ch, uint8_t csPin = PIN_CC1101_CS) {
    cc1101CalibrateSynth(ch, csPin);
}

// Wait until CC1101 finishes TX and returns to IDLE (MARCSTATE == 0x01)
inline bool cc1101WaitTxIdle(uint32_t timeoutMs = 150, uint8_t csPin = PIN_CC1101_CS) {
    uint32_t start = millis();
    delay(45);  // Minimum airtime guard (~53.3 ms at 4.8 kbps / 128b preamble / 14 B frame)
    while (millis() - start < timeoutMs) {
        uint8_t st = cc1101ReadMarcState(csPin);
        if (st == 0x01 || st == 0x00) {  // IDLE or SLEEP
            return true;
        }
        delay(2);
    }
    return false;
}

// Issue SPWD strobe (0x39) for true 0.2 uA CC1101 power-down (call after radio.standby())
inline void cc1101EnterPowerDown(uint8_t csPin = PIN_CC1101_CS) {
    cc1101Strobe(0x39, csPin);
}
#endif
