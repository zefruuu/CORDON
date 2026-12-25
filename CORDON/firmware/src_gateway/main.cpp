#include <Arduino.h>
#include <SPI.h>
#include <Preferences.h>
#include <RadioLib.h>
#include "protocol.h"

// Strict production security: never roll back NVS epoch on gateway reboot unless explicitly enabled for bench test
#ifndef CORDON_ALLOW_EPOCH_ROLLBACK
#define CORDON_ALLOW_EPOCH_ROLLBACK 0
#endif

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

// Benign burst/relay dedup buffer (populated ONLY AFTER successful AES-128-CCM auth; keyed by node+seq+mic)
struct DedupEntry {
    uint8_t  node_id;
    uint16_t seq_number;
    uint8_t  mic[CORDON_CCM_MIC_LEN];
    uint32_t timestamp_ms;
    bool     used;
};

DedupEntry recentAccepted[DEDUP_BUFFER_SIZE] = {};
uint8_t dedupIndex = 0;

// Strict per-node monotonic Anti-Replay + AES-128-CCM epoch tracking
#define MAX_TRACKED_NODES 16
struct NodeReplayState {
    uint8_t  node_id;
    uint32_t last_epoch;
    uint16_t last_seq;
    bool     used;
};

NodeReplayState replayTable[MAX_TRACKED_NODES] = {};


void IRAM_ATTR onRadioPacketInterrupt(void) {
    packetReceivedFlag = true;
}


bool isRecentAccepted(uint8_t nodeId, uint16_t seqNum, const uint8_t mic[CORDON_CCM_MIC_LEN]) {
    uint32_t now = millis();
    for (int i = 0; i < DEDUP_BUFFER_SIZE; i++) {
        if (recentAccepted[i].used &&
            recentAccepted[i].node_id == nodeId &&
            recentAccepted[i].seq_number == seqNum &&
            memcmp(recentAccepted[i].mic, mic, CORDON_CCM_MIC_LEN) == 0 &&
            (now - recentAccepted[i].timestamp_ms < CORDON_DEDUP_WINDOW_MS)) {
            return true;
        }
    }
    return false;
}


void recordAccepted(uint8_t nodeId, uint16_t seqNum, const uint8_t mic[CORDON_CCM_MIC_LEN]) {
    uint32_t now = millis();
    int slot = -1;
    for (int i = 0; i < DEDUP_BUFFER_SIZE; i++) {
        if (recentAccepted[i].used &&
            recentAccepted[i].node_id == nodeId &&
            recentAccepted[i].seq_number == seqNum &&
            memcmp(recentAccepted[i].mic, mic, CORDON_CCM_MIC_LEN) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        slot = dedupIndex;
        dedupIndex = (dedupIndex + 1) % DEDUP_BUFFER_SIZE;
    }
    recentAccepted[slot].node_id      = nodeId;
    recentAccepted[slot].seq_number   = seqNum;
    memcpy(recentAccepted[slot].mic, mic, CORDON_CCM_MIC_LEN);
    recentAccepted[slot].timestamp_ms = now;
    recentAccepted[slot].used         = true;
}


void loadNodeStateFromNvs(uint8_t nodeId, uint32_t& outEpoch, uint16_t& outSeq) {
    char eKey[12], sKey[12];
    snprintf(eKey, sizeof(eKey), "e_%u", nodeId);
    snprintf(sKey, sizeof(sKey), "s_%u", nodeId);
    Preferences prefs;
    outEpoch = 1;
    outSeq   = 0;
    if (prefs.begin("cordon_gw", true)) {
        uint32_t e = prefs.getULong(eKey, 1);
        outEpoch = (e == 0) ? 1 : e;
        outSeq   = prefs.getUShort(sKey, 0);
        prefs.end();
    }
}


void saveNodeStateToNvs(uint8_t nodeId, uint32_t epoch, uint16_t seq) {
    char eKey[12], sKey[12];
    snprintf(eKey, sizeof(eKey), "e_%u", nodeId);
    snprintf(sKey, sizeof(sKey), "s_%u", nodeId);
    Preferences prefs;
    if (prefs.begin("cordon_gw", false)) {
        uint32_t curEpoch = prefs.getULong(eKey, 0);
        // Never allow epoch downgrade in persistent NVS storage
        if (epoch > curEpoch) {
            prefs.putULong(eKey, epoch);
            prefs.putUShort(sKey, seq);
        } else if (epoch == curEpoch) {
            uint16_t curSeq = prefs.getUShort(sKey, 0);
            if (seq > curSeq) {
                prefs.putUShort(sKey, seq);
            }
        }
        prefs.end();
    }
}


int findOrAllocReplaySlot(uint8_t nodeId) {
    int freeSlot = -1;
    for (int i = 0; i < MAX_TRACKED_NODES; i++) {
        if (replayTable[i].used && replayTable[i].node_id == nodeId) {
            return i;
        }
        if (!replayTable[i].used && freeSlot < 0) {
            freeSlot = i;
        }
    }
    return freeSlot;
}


// Authenticate 14-byte CordonPacket using AES-128-CCM (4 B MIC) + monotonic sliding epoch window (no downgrade!)
bool authenticateAndDecrypt(const CordonPacket& pkt, CordonPayload& outPlain, uint32_t& outEpoch) {
    int slot = findOrAllocReplaySlot(pkt.node_id);

    if (slot >= 0 && replayTable[slot].used) {
        uint32_t curEpoch = replayTable[slot].last_epoch;
        uint16_t curSeq   = replayTable[slot].last_seq;

        // Fast path: same epoch with strictly higher sequence number
        if (pkt.seq_number > curSeq && cordonDecryptPacket(pkt, curEpoch, outPlain)) {
            replayTable[slot].last_seq = pkt.seq_number;
            saveNodeStateToNvs(pkt.node_id, curEpoch, pkt.seq_number);
            outEpoch = curEpoch;
            return true;
        }

        // Forward-only sliding epoch window [curEpoch + 1 .. curEpoch + CORDON_EPOCH_WINDOW]
        // Recovers transparently after sensor reboot or battery swap without accepting older epochs
        for (uint32_t step = 1; step <= CORDON_EPOCH_WINDOW; step++) {
            uint32_t cand = curEpoch + step;
            if (cordonDecryptPacket(pkt, cand, outPlain)) {
                replayTable[slot].last_epoch = cand;
                replayTable[slot].last_seq   = pkt.seq_number;
                saveNodeStateToNvs(pkt.node_id, cand, pkt.seq_number);
                outEpoch = cand;
                return true;
            }
        }
        return false;
    }

    // First contact from this node since gateway boot: load persistent monotonic (hintEpoch, hintSeq) from NVS
    uint32_t hintEpoch = 1;
    uint16_t hintSeq   = 0;
    loadNodeStateFromNvs(pkt.node_id, hintEpoch, hintSeq);

    uint32_t matchedEpoch = 0;
    bool matched = false;

    // Step 0: same NVS epoch requires strictly higher sequence number than persisted hintSeq
    if (pkt.seq_number > hintSeq && cordonDecryptPacket(pkt, hintEpoch, outPlain)) {
        matchedEpoch = hintEpoch;
        matched = true;
    }

    // Steps 1..64: strictly forward epoch window [hintEpoch + 1 .. hintEpoch + 64]
    if (!matched) {
        for (uint32_t step = 1; step <= 64; step++) {
            uint32_t cand = hintEpoch + step;
            if (cordonDecryptPacket(pkt, cand, outPlain)) {
                matchedEpoch = cand;
                matched = true;
                break;
            }
        }
    }

#if CORDON_ALLOW_EPOCH_ROLLBACK
    // Disabled in production builds: prevents Epoch Downgrade + Replay attacks
    if (!matched && hintEpoch > 1) {
        uint32_t maxScan = (hintEpoch - 1 < 64) ? (hintEpoch - 1) : 64;
        for (uint32_t cand = 1; cand <= maxScan; cand++) {
            if (cordonDecryptPacket(pkt, cand, outPlain)) {
                matchedEpoch = cand;
                matched = true;
                break;
            }
        }
    }
#endif

    if (!matched) {
        return false;
    }

    if (slot < 0) {
        slot = 0;  // Evict oldest slot if >16 distinct nodes
    }
    replayTable[slot].node_id    = pkt.node_id;
    replayTable[slot].last_epoch = matchedEpoch;
    replayTable[slot].last_seq   = pkt.seq_number;
    replayTable[slot].used       = true;
    saveNodeStateToNvs(pkt.node_id, matchedEpoch, pkt.seq_number);
    outEpoch = matchedEpoch;
    return true;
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
        Serial.printf("[GATEWAY] CC1101 begin error: %d\n", state);
        return false;
    }

    // Override RadioLib 6.6.0 default PQT with PQT=2 (8-bit threshold)
    state = radio.setPreambleLength(CORDON_PREAMBLE_BITS, CORDON_PQT_BITS);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[GATEWAY] CC1101 setPreambleLength error: %d\n", state);
        return false;
    }

    state = radio.setSyncWord(CORDON_SYNC_WORD_H, CORDON_SYNC_WORD_L);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[GATEWAY] CC1101 setSyncWord error: %d\n", state);
        return false;
    }

    state = radio.setCrcFiltering(false);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[GATEWAY] CC1101 setCrcFiltering error: %d\n", state);
        return false;
    }

    state = radio.fixedPacketLengthMode(sizeof(CordonPacket));
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[GATEWAY] CC1101 fixedPacketLengthMode error: %d\n", state);
        return false;
    }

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
        Serial.printf("[GATEWAY] CC1101 startReceive error: %d\n", state);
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
        Serial.printf("[GATEWAY] CC1101 Init OK! AES-128-CCM + FHSS=%d (%d ch, 14 B frame)\n",
                      CORDON_FHSS_ENABLE, CORDON_FHSS_CHANNELS);
        triggerLedBlink(250);
    } else {
        Serial.println("[GATEWAY] Failed to initialize CC1101");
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
                // Check RXBYTES before flushing IDLE so an in-flight packet is never lost
                if (marc == 0x01 && cc1101ReadRxBytes() >= sizeof(CordonPacket)) {
                    packetReceivedFlag = true;
                } else {
                    Serial.printf("[GATEWAY] Recovering CC1101 RX (MARCSTATE=0x%02X)\n", marc);
                    resumeListeningOnCurrentChannel();
                }
            } else if (!packetReceivedFlag && (nowMs - lastCalMs >= 30000) && (cc1101ReadPktStatus() & 0x28) == 0) {
                lastCalMs = nowMs;
                cc1101CalibrateAllChannels();
                resumeListeningOnCurrentChannel();
            }
        }
        Serial.printf("[GATEWAY] CC1101 ONLINE | AES-CCM + FHSS Scanning (ch=%u)...\n", currentRxCh);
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

    uint8_t rawBytes[sizeof(CordonPacket)] = {0};
    int state = radio.readData(rawBytes, sizeof(CordonPacket));

    if (state == RADIOLIB_ERR_NONE) {
        float rssi = radio.getRSSI();
        CordonPacket pkt;
        memcpy(&pkt, rawBytes, sizeof(CordonPacket));

        if (pkt.crc != calcCordonCRC(pkt)) {
            Serial.printf("[GATEWAY] Invalid CRC on ch=%u\n", currentRxCh);
            resumeListeningOnCurrentChannel();
            return;
        }

        // Fast skip for harmless Burst-2 / Repeater duplicates (keyed with unforgeable 4 B MIC)
        if (isRecentAccepted(pkt.node_id, pkt.seq_number, pkt.mic)) {
            Serial.printf("[GATEWAY] Duplicate burst/relay ignored (node=%u, seq=%u)\n",
                          pkt.node_id, pkt.seq_number);
            resumeListeningOnCurrentChannel();
            return;
        }

        CordonPayload plain;
        uint32_t matchedEpoch = 0;
        if (!authenticateAndDecrypt(pkt, plain, matchedEpoch)) {
            Serial.printf("[GATEWAY] AES-128-CCM AUTH/REPLAY REJECTED (node=%u, seq=%u, ch=%u)\n",
                          pkt.node_id, pkt.seq_number, currentRxCh);
            resumeListeningOnCurrentChannel();
            return;
        }

        recordAccepted(pkt.node_id, pkt.seq_number, pkt.mic);
        triggerLedBlink(100);

        float bat = plain.battery_mv / 1000.0f;
        int radar = (plain.sensor_flags & FLAG_RADAR) ? 1 : 0;
        int metal = (plain.sensor_flags & FLAG_METAL) ? 1 : 0;

        Serial.printf("{\"id\":%u,\"type\":%u,\"flags\":%u,\"radar\":%d,\"metal\":%d,\"bat\":%.2f,\"hops\":%u,\"rssi\":%.1f,\"seq\":%u,\"epoch\":%lu,\"ch\":%u,\"auth\":\"CCM\"}\n",
                      pkt.node_id, plain.msg_type, plain.sensor_flags, radar, metal, bat,
                      pkt.hops, rssi, pkt.seq_number, (unsigned long)matchedEpoch, currentRxCh);
    } else {
        Serial.printf("[GATEWAY] Error reading packet: %d\n", state);
    }

    resumeListeningOnCurrentChannel();
}
