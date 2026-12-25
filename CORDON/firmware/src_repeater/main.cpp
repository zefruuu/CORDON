#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>

// Zero-Trust Repeater: AES-128 key is intentionally NOT compiled into repeater firmware.
// Repeater validates CRC-16, deduplicates (node_id, seq_number, mic), increments open HOPS, and relays via Adaptive FHSS.
#define CORDON_NO_CRYPTO_KEY 1
#include "protocol.h"

CC1101 radio = new Module(PIN_CC1101_CS, PIN_CC1101_GDO0, RADIOLIB_NC, RADIOLIB_NC, SPI);

volatile bool packetReceivedFlag = false;
bool     radioReady      = false;
uint32_t lastStatusMs    = 0;
uint32_t lastCalMs       = 0;
uint8_t  currentRxCh     = 2;  // Starts at nominal 433.92 MHz
uint32_t channelSetAtUs  = 0;
uint32_t pqtHoldUntilUs  = 0;
uint32_t sfdLockUntilUs  = 0;
bool     ledActive       = false;
uint32_t ledOnAtMs       = 0;
uint32_t ledDurationMs   = 0;

void triggerLedBlink(uint32_t durationMs) {
    digitalWrite(PIN_STATUS_LED, LOW);
    ledActive     = true;
    ledOnAtMs     = millis();
    ledDurationMs = durationMs;
}

// Include 4-byte unforgeable MIC in dedup key to prevent unauthenticated CRC-valid dedup poisoning
struct DedupEntry {
    uint8_t  node_id;
    uint16_t seq_number;
    uint8_t  mic[CORDON_CCM_MIC_LEN];
    uint32_t timestamp_ms;
    bool     used;
};

DedupEntry dedupBuffer[DEDUP_BUFFER_SIZE] = {};
uint8_t dedupIndex = 0;


void IRAM_ATTR onRadioPacketInterrupt(void) {
    packetReceivedFlag = true;
}


bool isDuplicatePacket(uint8_t nodeId, uint16_t seqNum, const uint8_t mic[CORDON_CCM_MIC_LEN]) {
    uint32_t now = millis();
    int existingSlot = -1;

    for (int i = 0; i < DEDUP_BUFFER_SIZE; i++) {
        if (dedupBuffer[i].used &&
            dedupBuffer[i].node_id == nodeId &&
            dedupBuffer[i].seq_number == seqNum &&
            memcmp(dedupBuffer[i].mic, mic, CORDON_CCM_MIC_LEN) == 0) {
            if (now - dedupBuffer[i].timestamp_ms < CORDON_DEDUP_WINDOW_MS) {
                return true;
            }
            existingSlot = i;
            break;
        }
    }

    int slot = (existingSlot >= 0) ? existingSlot : dedupIndex;
    dedupBuffer[slot].node_id      = nodeId;
    dedupBuffer[slot].seq_number   = seqNum;
    memcpy(dedupBuffer[slot].mic, mic, CORDON_CCM_MIC_LEN);
    dedupBuffer[slot].timestamp_ms = now;
    dedupBuffer[slot].used         = true;
    if (existingSlot < 0) {
        dedupIndex = (dedupIndex + 1) % DEDUP_BUFFER_SIZE;
    }

    return false;
}


// Fast zero-allocation channel hop (~45 us SPI + ~130 us synth settle, no heap allocs, no ISR churn)
void fastHopToRxChannel(uint8_t ch) {
    currentRxCh = ch % CORDON_FHSS_CHANNELS;
    cc1101FastHopRx(currentRxCh);
    channelSetAtUs = micros();
    pqtHoldUntilUs = 0;
    sfdLockUntilUs = 0;
}


void resumeListeningOnCurrentChannel() {
    packetReceivedFlag = false;
    cc1101FastHopRx(currentRxCh);
    channelSetAtUs = micros();
    pqtHoldUntilUs = 0;
    sfdLockUntilUs = 0;
}


// Select a clean FHSS sub-channel via Listen-Before-Talk RSSI check (2.0 ms exact microsecond dwell)
uint8_t selectCleanTxChannel(uint8_t startCh) {
#if !CORDON_FHSS_ENABLE
    (void)startCh;
    return 2;
#else
    uint8_t bestCh = startCh % CORDON_FHSS_CHANNELS;
    float   bestRssi = 0.0f;

    for (uint8_t offset = 0; offset < CORDON_FHSS_CHANNELS; offset++) {
        uint8_t ch = (startCh + offset) % CORDON_FHSS_CHANNELS;
        cc1101FastHopRx(ch);
        delayMicroseconds(2000);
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
        Serial.printf("[REPEATER] CC1101 begin error: %d\n", state);
        return false;
    }

    // Override RadioLib 6.6.0 default PQT with PQT=2 (8-bit threshold)
    state = radio.setPreambleLength(CORDON_PREAMBLE_BITS, CORDON_PQT_BITS);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[REPEATER] CC1101 setPreambleLength error: %d\n", state);
        return false;
    }

    state = radio.setSyncWord(CORDON_SYNC_WORD_H, CORDON_SYNC_WORD_L);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[REPEATER] CC1101 setSyncWord error: %d\n", state);
        return false;
    }

    state = radio.setCrcFiltering(false);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[REPEATER] CC1101 setCrcFiltering error: %d\n", state);
        return false;
    }

    state = radio.fixedPacketLengthMode(sizeof(CordonPacket));
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[REPEATER] CC1101 fixedPacketLengthMode error: %d\n", state);
        return false;
    }

    // Seed PRNG using RF noise entropy from CC1101 RSSI + chip MAC
    uint32_t seed = (uint32_t)ESP.getEfuseMac();
    seed ^= ((uint32_t)radio.randomByte() << 24) | ((uint32_t)radio.randomByte() << 16)
          | ((uint32_t)radio.randomByte() << 8)  | (uint32_t)radio.randomByte();
    randomSeed(seed);

#if CORDON_FHSS_ENABLE
    // Calibrate ALL 4 FHSS sub-channels (TI DN025 FSCAL3..1 table) and switch to manual calibration for ~150 us fast hopping
    cc1101ConfigureFastFhssCal(true);
    cc1101CalibrateAllChannels();
    cc1101CalibrateSynth(2);
    lastCalMs = millis();
#endif

    // Enter RX FIRST so IOCFG0 (0x46) stabilizes GDO0 HIGH before attaching RISING ISR (prevents false boot IRQ)
    state = radio.startReceive();
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[REPEATER] CC1101 startReceive error: %d\n", state);
        return false;
    }
    delayMicroseconds(200);
    packetReceivedFlag = false;
    radio.setPacketReceivedAction(onRadioPacketInterrupt);

    currentRxCh = 2;
    channelSetAtUs = micros();
    pqtHoldUntilUs = 0;
    sfdLockUntilUs = 0;
    return true;
}


void setup() {
    pinMode(PIN_STATUS_LED, OUTPUT);
    digitalWrite(PIN_STATUS_LED, HIGH);  // LED OFF (active low)

    Serial.begin(115200);
    Serial.setTxTimeoutMs(10);  // Avoid HWCDC blocking when disconnected and prevent tries=0 underflow in HWCDC::write()
    delay(1500);

    radioReady = initRadioCC1101();
    if (radioReady) {
        Serial.printf("[REPEATER] CC1101 Init OK! Zero-trust FHSS=%d (%d ch, 14 B frame)\n",
                      CORDON_FHSS_ENABLE, CORDON_FHSS_CHANNELS);
        triggerLedBlink(250);
    } else {
        Serial.println("[REPEATER] Failed to initialize CC1101");
    }
}


void loop() {
    if (!radioReady) {
        digitalWrite(PIN_STATUS_LED, !digitalRead(PIN_STATUS_LED));
        delay(1000);
        radioReady = initRadioCC1101();
        return;
    }

    uint32_t nowMs = millis();
    if (ledActive && (nowMs - ledOnAtMs >= ledDurationMs)) {
        digitalWrite(PIN_STATUS_LED, HIGH);
        ledActive = false;
    }

    // Periodic health check & temperature-drift synth recalibration (only when truly idle)
    if (nowMs - lastStatusMs >= 5000) {
        lastStatusMs = nowMs;
        if (!packetReceivedFlag && sfdLockUntilUs == 0) {
            uint8_t marc = cc1101ReadMarcState();
            if (!packetReceivedFlag && (marc == 0x11 || marc == 0x01)) {
                // Before flushing IDLE, check if a complete packet just arrived in RX FIFO
                if (marc == 0x01 && cc1101ReadRxBytes() >= sizeof(CordonPacket)) {
                    packetReceivedFlag = true;
                } else {
                    Serial.printf("[REPEATER] Recovering CC1101 RX (MARCSTATE=0x%02X)\n", marc);
                    resumeListeningOnCurrentChannel();
                }
            } else if (!packetReceivedFlag && (nowMs - lastCalMs >= 30000) && (cc1101ReadPktStatus() & 0x28) == 0) {
                // Periodic per-channel SCAL every 30 s when channel is quiet to compensate temperature drift
                lastCalMs = nowMs;
                cc1101CalibrateAllChannels();
                resumeListeningOnCurrentChannel();
            }
        }
        Serial.printf("[REPEATER] CC1101 ONLINE | FHSS Scanning 433.42..434.17 MHz (ch=%u)...\n", currentRxCh);
    }

    if (!packetReceivedFlag) {
#if CORDON_FHSS_ENABLE
        uint32_t nowUs = micros();
        uint8_t pktSt = cc1101ReadPktStatus();

        // Stage 2: 16-bit Sync Word (SFD, bit 3) confirmed -> lock 42 ms for 14 B payload (23.3 ms)
        if (pktSt & 0x08) {
            if (sfdLockUntilUs == 0) {
                sfdLockUntilUs = nowUs + CORDON_FHSS_SFD_LOCK_US;
            }
        } else if (pktSt & 0x20) {
            // Stage 1: Preamble detected (PQT_REACHED, bit 5) -> short rolling hold gated by RSSI, capped at 32 ms
            if (cc1101ReadLiveRssiDbm() > CORDON_FHSS_PQT_MIN_RSSI) {
                uint32_t capUs = channelSetAtUs + CORDON_FHSS_PQT_MAX_US;
                uint32_t wantUs = nowUs + CORDON_FHSS_PQT_HOLD_US;
                pqtHoldUntilUs = ((int32_t)(capUs - wantUs) > 0) ? wantUs : capUs;
            }
        }

        bool sfdLocked = (sfdLockUntilUs != 0 && (int32_t)(sfdLockUntilUs - nowUs) > 0);
        bool pqtHeld   = (pqtHoldUntilUs != 0 && (int32_t)(pqtHoldUntilUs - nowUs) > 0);

        if (!sfdLocked && !pqtHeld && (nowUs - channelSetAtUs >= CORDON_FHSS_DWELL_US)) {
            if (cc1101ReadRxBytes() >= sizeof(CordonPacket)) {
                packetReceivedFlag = true;
            } else if (!packetReceivedFlag) {
                fastHopToRxChannel((currentRxCh + 1) % CORDON_FHSS_CHANNELS);
            }
        }
#endif
        if (!packetReceivedFlag) {
            delayMicroseconds(200);
            return;
        }
    }

    packetReceivedFlag = false;
    pqtHoldUntilUs = 0;
    sfdLockUntilUs = 0;

    if (cc1101ReadRxBytes() < sizeof(CordonPacket)) {
        resumeListeningOnCurrentChannel();
        return;
    }

    CordonPacket packet;
    int state = radio.readData(reinterpret_cast<uint8_t*>(&packet), sizeof(packet));
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[REPEATER] CC1101 readData error: %d\n", state);
        resumeListeningOnCurrentChannel();
        return;
    }

    if (packet.crc != calcCordonCRC(packet)) {
        Serial.printf("[REPEATER] CRC error on ch=%u from node %u, seq %u\n",
                      currentRxCh, packet.node_id, packet.seq_number);
        resumeListeningOnCurrentChannel();
        return;
    }

    if (isDuplicatePacket(packet.node_id, packet.seq_number, packet.mic)) {
        Serial.printf("[REPEATER] Duplicate packet from node %u, seq %u\n", packet.node_id, packet.seq_number);
        resumeListeningOnCurrentChannel();
        return;
    }

    if (packet.hops >= CORDON_MAX_HOPS) {
        Serial.printf("[REPEATER] Hop limit (%d) reached for node %u, seq %u\n",
                      CORDON_MAX_HOPS, packet.node_id, packet.seq_number);
        resumeListeningOnCurrentChannel();
        return;
    }

    float rssi = radio.getRSSI();
    uint8_t rxCh = currentRxCh;
    packet.hops++;
    packet.crc = calcCordonCRC(packet);

    // Anti-collision backoff (80..220 ms) before adaptive clean-channel relay
    delay(random(80, 221));

    // Mask RX ISR during CCA + TX so own GDO0 end-of-TX edge never triggers RX handler
    radio.clearPacketReceivedAction();
    // Start search at (rxCh + 2) % 4 -> orthogonal to Sensor Burst-2 on (rxCh + 1) % 4!
    uint8_t txCh = selectCleanTxChannel((rxCh + 2) % CORDON_FHSS_CHANNELS);
    cc1101FastSetFreqIdle(txCh);
    triggerLedBlink(80);

    Serial.printf("[REPEATER] Forwarding node %u, seq %u (hop %u -> %u, rxCh=%u -> txCh=%u, RSSI %.1f dBm)\n",
                  packet.node_id, packet.seq_number, packet.hops - 1, packet.hops, rxCh, txCh, rssi);

    state = radio.startTransmit(reinterpret_cast<uint8_t*>(&packet), sizeof(packet));
    if (state == RADIOLIB_ERR_NONE) {
        cc1101WaitTxIdle(150);
        radio.finishTransmit();
    } else {
        Serial.printf("[REPEATER] CC1101 transmit error: %d\n", state);
        radio.standby();
    }

    // Re-enter RX via RadioLib once after TX so IOCFG0=0x46 is restored before re-attaching ISR
    currentRxCh = (txCh + 1) % CORDON_FHSS_CHANNELS;
    cc1101FastSetFreqIdle(currentRxCh);
    radio.startReceive();
    delayMicroseconds(200);
    packetReceivedFlag = false;
    radio.setPacketReceivedAction(onRadioPacketInterrupt);
    channelSetAtUs = micros();
    pqtHoldUntilUs = 0;
    sfdLockUntilUs = 0;
}
