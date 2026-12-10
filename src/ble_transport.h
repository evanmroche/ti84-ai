#pragma once

// BLE relay transport (NimBLE GATT server).
//
// The ESP32 is the peripheral; the iPhone app is the central. The ESP32
// notifies request frames on REQ; the phone writes response frames on RESP
// and reads status JSON from INFO. Frame layout: frame_codec.h.
//
// Threading: NimBLE callbacks run on the NimBLE host task; pump/take/enqueue
// run on the Arduino loop task. State shared between them is guarded by
// g_lock (a FreeRTOS spinlock). The request queue, the reassembler, and the
// policy trackers are each owned by a single task (noted at their
// definitions).
//
// Power: PowerManager decides when idle/active connection params and the
// fast/slow advertising interval apply (Mode A: stay connected).

#include <Arduino.h>
#include <vector>

#include "freertos/FreeRTOS.h"

#include "NimBLEDevice.h"

#include "ble_protocol.h"
#include "frame_codec.h"
#include "power_manager.h"

namespace BleTransport {

namespace {

constexpr uint8_t kFramesPerPump = 24;  // cap frames notified per pump() call
// Largest frame: 3-byte header + (MTU - 6) chunk. The preferred MTU is 517
// and BLE allows up to 527, so size for 3 + (527 - 6) = 524 with slack.
constexpr size_t kFrameBufLen = 528;
// RESP value cap: the largest frame the phone can write at MTU 527, so a
// big-MTU write is never truncated by the attribute limit (default 512).
constexpr uint16_t kRespMaxLen = 524;
constexpr uint8_t kRespSlots = 2;       // completed responses waiting to drain
constexpr size_t kInfoJsonLen = 192;

struct QueueEntry {
    uint8_t msgId;
    std::vector<uint8_t> payload;
    size_t offset = 0;     // bytes already notified
    uint8_t nextFrag = 0;  // fragIndex of the next frame to send
    bool sentDone = false; // every byte has been notified
    bool isPhoto = false;  // PHOTO chunk entry: PhotoSender owns the drop
};

struct RespSlot {
    uint8_t msgId = 0;
    size_t len = 0;
    bool ready = false;
};

// --- shared state ---------------------------------------------------------

portMUX_TYPE g_lock = portMUX_INITIALIZER_UNLOCKED;

// Link state (written by host-task callbacks, read by both tasks).
bool g_connected = false;
bool g_subscribed = false;  // phone enabled REQ notifications
uint16_t g_mtu = 23;
uint16_t g_connHandle = 0;

// Completed responses (written by onWrite under the lock, drained by the
// loop task). g_overflow flags a response that exceeded kMaxMessageBytes.
RespSlot g_resp[kRespSlots];
uint8_t g_respData[kRespSlots][frame::kMaxMessageBytes];
uint8_t g_overflowMsgId = 0;
bool g_overflow = false;

// Advertising / connection-parameter policy trackers (guarded by g_lock).
bool g_advEnabled = false;
uint16_t g_appliedAdvInterval = 0;
int8_t g_connParamsApplied = -1;  // -1 none, 0 active, 1 idle
unsigned long g_advStopMs = 0;    // advertising ends here if still unlinked

// Request queue. Owned by the loop task (enqueue/pump/dropHead/restartHead).
std::vector<QueueEntry> g_queue;

// Frame msgId counter; wraps 255 -> 0. Shared by relay requests and photo
// chunks so no two live messages ever carry the same msgId.
uint8_t g_nextMsgId = 1;

NimBLEServer *g_server = nullptr;
NimBLECharacteristic *g_reqChar = nullptr;
NimBLECharacteristic *g_respChar = nullptr;
NimBLECharacteristic *g_infoChar = nullptr;
NimBLEAdvertising *g_adv = nullptr;

// Response reassembler. Owned by the host task (fed in onWrite only).
frame::Reassembler g_reasm;

// --- policy helpers (loop task) -------------------------------------------

void applyConnParams(bool idle) {
    portENTER_CRITICAL(&g_lock);
    const int8_t want = idle ? 1 : 0;
    if (g_connParamsApplied == want) {
        portEXIT_CRITICAL(&g_lock);
        return;
    }
    const uint16_t handle = g_connHandle;
    g_connParamsApplied = want;
    portEXIT_CRITICAL(&g_lock);

    if (g_server == nullptr || handle == 0) return;
    const PowerManager::ConnParams p =
        idle ? PowerManager::idleParams() : PowerManager::activeParams();
    g_server->updateConnParams(handle, p.min, p.max, p.latency, p.timeout);
}

void setAdvInterval(uint16_t interval) {
    if (g_adv == nullptr) return;
    g_adv->setMinInterval(interval);
    g_adv->setMaxInterval(interval);
    g_adv->stop();
    g_adv->start();
    portENTER_CRITICAL(&g_lock);
    g_appliedAdvInterval = interval;
    portEXIT_CRITICAL(&g_lock);
}

void restartAdvertising() {
    setAdvInterval(PowerManager::advInterval());
    portENTER_CRITICAL(&g_lock);
    g_advEnabled = true;
    g_advStopMs = millis() + ble::kAdvStopMs;
    portEXIT_CRITICAL(&g_lock);
}

// --- callbacks --------------------------------------------------------------

class ServerCallbacks : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer *server, NimBLEConnInfo &info) override {
        portENTER_CRITICAL(&g_lock);
        g_connected = true;
        g_connHandle = info.getConnHandle();
        g_subscribed = false;
        g_mtu = info.getMTU();
        g_connParamsApplied = -1;  // force a fresh apply on the next poll
        portEXIT_CRITICAL(&g_lock);

        g_reasm.reset();  // host task only; safe from onConnect

        PowerManager::noteActivity();
        applyConnParams(false);  // active params while a request may flow

        Serial.printf("[ble] connected handle=%u mtu=%u\n",
                      (unsigned)g_connHandle, (unsigned)g_mtu);
    }

    void onDisconnect(NimBLEServer *server, NimBLEConnInfo &info, int reason) override {
        portENTER_CRITICAL(&g_lock);
        g_connected = false;
        g_subscribed = false;
        g_mtu = 23;
        g_connHandle = 0;
        g_connParamsApplied = -1;
        portEXIT_CRITICAL(&g_lock);

        PowerManager::onDisconnect();  // restarts the fast advertising window
        restartAdvertising();

        Serial.printf("[ble] disconnected reason=%d\n", reason);
    }

    void onMTUChange(uint16_t mtu, NimBLEConnInfo &info) override {
        portENTER_CRITICAL(&g_lock);
        g_mtu = mtu;
        portEXIT_CRITICAL(&g_lock);
        Serial.printf("[ble] mtu=%u\n", (unsigned)mtu);
    }
};

class ReqCallbacks : public NimBLECharacteristicCallbacks {
    void onSubscribe(NimBLECharacteristic *ch, NimBLEConnInfo &info, uint16_t subValue) override {
        // subValue bit0 = notify enabled, bit1 = indicate enabled.
        const bool on = (subValue & 0x01) != 0;
        portENTER_CRITICAL(&g_lock);
        g_subscribed = on;
        portEXIT_CRITICAL(&g_lock);
        Serial.printf("[ble] req notify %s\n", on ? "on" : "off");
    }
};

class RespCallbacks : public NimBLECharacteristicCallbacks {
    // Keep this fast: decode, feed the reassembler, hand off a copy. All the
    // parsing and matching happen on the loop task.
    void onWrite(NimBLECharacteristic *ch, NimBLEConnInfo &info) override {
        const NimBLEAttValue val = ch->getValue();
        if (val.size() < frame::kHeaderLen) return;

        uint8_t msgId = 0;
        uint8_t fragIndex = 0;
        bool last = false;
        frame::decodeHeader(val.data(), val.size(), msgId, fragIndex, last);

        PowerManager::noteActivity();

        portENTER_CRITICAL(&g_lock);
        const frame::FeedResult res = g_reasm.feed(
            msgId, fragIndex, last,
            val.data() + frame::kHeaderLen, val.size() - frame::kHeaderLen,
            millis());

        if (res == frame::FeedResult::kOverflow) {
            g_overflow = true;
            g_overflowMsgId = msgId;
        } else if (res == frame::FeedResult::kComplete) {
            // Hand off a copy so the reassembler is free for the next message.
            uint8_t slot = 0;
            for (uint8_t i = 0; i < kRespSlots; i++) {
                if (!g_resp[i].ready) {
                    slot = i;
                    break;
                }
                slot = 0;  // both busy: replace the oldest
            }
            g_resp[slot].msgId = msgId;
            g_resp[slot].len = g_reasm.size();
            memcpy(g_respData[slot], g_reasm.data(), g_reasm.size());
            g_resp[slot].ready = true;
            g_reasm.release(msgId);
        }
        portEXIT_CRITICAL(&g_lock);
    }
};

class InfoCallbacks : public NimBLECharacteristicCallbacks {
    void onRead(NimBLECharacteristic *ch, NimBLEConnInfo &info) override {
        bool conn = false;
        bool sub = false;
        uint16_t mtu = 23;
        portENTER_CRITICAL(&g_lock);
        conn = g_connected;
        sub = g_subscribed;
        mtu = g_mtu;
        portEXIT_CRITICAL(&g_lock);

        // First three fields are the phone-facing handshake: proto must be 1,
        // fw is logged whole, maxMsg is the ESP32-side reassembly cap (RESP
        // direction), maxReq the request cap (REQ direction, phone-side).
        // The rest are ESP32-side diagnostics.
        char json[kInfoJsonLen];
        int n = snprintf(json, sizeof(json),
                         "{\"proto\":%d,\"fw\":\"%s\",\"maxMsg\":%u,\"maxReq\":%u,"
                         "\"st\":%d,\"sub\":%d,\"mtu\":%u,\"q\":%u,\"heap\":%u}",
                         ble::kProtoVersion,
                         ble::kFwVersion,
                         (unsigned)frame::kMaxMessageBytes,
                         (unsigned)frame::kMaxRequestBytes,
                         conn ? (sub ? 2 : 1) : 0,
                         sub ? 1 : 0,
                         (unsigned)mtu,
                         (unsigned)g_queue.size(),
                         (unsigned)ESP.getFreeHeap());
        if (n < 0) n = 0;
        if (n >= (int)sizeof(json)) n = (int)sizeof(json) - 1;
        ch->setValue((const uint8_t *)json, (size_t)n);
    }
};

ServerCallbacks g_serverCb;
ReqCallbacks g_reqCb;
RespCallbacks g_respCb;
InfoCallbacks g_infoCb;

}  // namespace

// --- public API -------------------------------------------------------------

void begin() {
    PowerManager::begin();

    NimBLEDevice::init(ble::kDeviceName);
    // Public address is the default; set it explicitly for clarity. The
    // ESP32 base MAC is stable across boots, so the app sees a stable peer.
    NimBLEDevice::setOwnAddrType(BLE_OWN_ADDR_PUBLIC);
    // Preferred local MTU so iOS can pick its largest value (typical
    // 185/247). Everything must still work at the default 23.
    NimBLEDevice::setMTU(ble::kPreferredMtu);

    g_server = NimBLEDevice::createServer();
    g_server->setCallbacks(&g_serverCb);
    g_server->advertiseOnDisconnect(false);  // we restart advertising manually

    NimBLEService *svc = g_server->createService(ble::kServiceUuid);

    // REQ: ESP32 -> phone. Notify only; the CCCD is added by the NimBLE host.
    g_reqChar = svc->createCharacteristic(ble::kReqUuid, NIMBLE_PROPERTY::NOTIFY);
    g_reqChar->setCallbacks(&g_reqCb);

    // RESP: phone -> ESP32. Write with response.
    g_respChar = svc->createCharacteristic(ble::kRespUuid, NIMBLE_PROPERTY::WRITE,
                                           kRespMaxLen);
    g_respChar->setCallbacks(&g_respCb);

    // INFO: status JSON, read by the phone.
    g_infoChar = svc->createCharacteristic(ble::kInfoUuid, NIMBLE_PROPERTY::READ);
    g_infoChar->setCallbacks(&g_infoCb);

    g_server->start();

    g_adv = NimBLEDevice::getAdvertising();
    g_adv->setName(ble::kDeviceName);
    g_adv->addServiceUUID(ble::kServiceUuid);
    restartAdvertising();

    Serial.printf("[ble] up as %s\n", ble::kDeviceName);
}

// Queue a request payload for notification. Loop task only. Returns false
// when the queue is full. isPhoto marks PHOTO chunk entries: pump sends
// them like any entry, but PhotoSender (not RelayClient) drops them.
bool enqueue(uint8_t msgId, const uint8_t *payload, size_t len,
             bool isPhoto = false) {
    if (g_queue.size() >= ble::kQueueLimit) return false;
    QueueEntry entry;
    entry.msgId = msgId;
    entry.payload.assign(payload, payload + len);
    entry.isPhoto = isPhoto;
    g_queue.push_back(std::move(entry));
    return true;
}

// Notify up to kFramesPerPump frames of the head entry. Loop task only.
// Stops early when the link is down, the phone has not subscribed, or the
// notify buffer pool is full (the offset is not advanced on failure).
void pump() {
    // Drop completed PHOTO heads first so the queue advances. Photo chunks
    // are fire-and-forget; a sent head must never block a relay request or
    // the next chunk behind it. headSent() excludes photo entries (they are
    // not relay requests), so this is the photo-side drop. RelayClient drops
    // request heads. Loop task only: the queue has a single owner.
    while (!g_queue.empty() && g_queue.front().isPhoto && g_queue.front().sentDone) {
        g_queue.erase(g_queue.begin());
    }
    if (g_queue.empty()) return;
    QueueEntry &entry = g_queue.front();
    if (entry.sentDone) return;

    bool connected = false;
    bool subscribed = false;
    uint16_t mtu = 23;
    uint16_t handle = 0;
    portENTER_CRITICAL(&g_lock);
    connected = g_connected;
    subscribed = g_subscribed;
    mtu = g_mtu;
    handle = g_connHandle;
    portEXIT_CRITICAL(&g_lock);

    if (!connected || !subscribed) return;
    // maxChunkForMtu already excludes the 3-byte header and the ATT overhead.
    const size_t payloadChunk = frame::maxChunkForMtu(mtu);
    if (payloadChunk == 0) return;
    // The head message must fit the 256-fragment ceiling at this MTU, or
    // fragIndex wraps and the phone never completes it. send() refused
    // anything wider at queue time, so this only fires when the MTU dropped
    // mid-connection. Hold the head until the MTU allows it (a reconnect
    // renegotiates and unblocks the stream).
    if (entry.payload.size() > frame::kMaxFragments * payloadChunk) return;

    bool sentAny = false;
    for (uint8_t i = 0; i < kFramesPerPump; i++) {
        const size_t avail = entry.payload.size() - entry.offset;
        const size_t chunkLen = avail < payloadChunk ? avail : payloadChunk;
        const bool last = (entry.offset + chunkLen >= entry.payload.size());

        uint8_t buf[kFrameBufLen];
        const size_t len = frame::encodeFrame(buf, sizeof(buf), entry.msgId,
                                              entry.nextFrag, last,
                                              entry.payload.data() + entry.offset,
                                              chunkLen);
        if (len == 0) return;

        if (!g_reqChar->notify(buf, len, handle)) {
            break;  // pool full or link busy; retry on the next pump
        }
        entry.offset += chunkLen;
        entry.nextFrag++;
        sentAny = true;
        if (last) {
            entry.sentDone = true;
            break;
        }
    }
    if (sentAny) PowerManager::noteActivity();
}

// Take one completed response. Loop task only. Returns false when no
// response is pending. cap must be at least frame::kMaxMessageBytes.
bool takeResponse(uint8_t *msgId, uint8_t *buf, size_t cap, size_t *len) {
    portENTER_CRITICAL(&g_lock);
    for (uint8_t i = 0; i < kRespSlots; i++) {
        if (!g_resp[i].ready) continue;
        *msgId = g_resp[i].msgId;
        *len = g_resp[i].len;
        const size_t copy = *len < cap ? *len : cap;
        memcpy(buf, g_respData[i], copy);
        g_resp[i].ready = false;
        portEXIT_CRITICAL(&g_lock);
        return true;
    }
    portEXIT_CRITICAL(&g_lock);
    return false;
}

// True when the last completed response for a msgId exceeded the cap.
// Loop task only.
bool takeOverflow(uint8_t *msgId) {
    portENTER_CRITICAL(&g_lock);
    const bool has = g_overflow;
    if (has) {
        *msgId = g_overflowMsgId;
        g_overflow = false;
    }
    portEXIT_CRITICAL(&g_lock);
    return has;
}

// Restart the head entry from fragment 0 under a FRESH msgId (retry or
// deferred resend: same JSON id, new msgId, because the phone may still owe
// a message tagged with the old one). Loop task only.
bool restartHead(uint8_t newMsgId) {
    if (g_queue.empty()) return false;
    g_queue.front().msgId = newMsgId;
    g_queue.front().offset = 0;
    g_queue.front().nextFrag = 0;
    g_queue.front().sentDone = false;
    return true;
}

// Drop the head entry (request finished or abandoned). Loop task only.
void dropHead() {
    if (!g_queue.empty()) g_queue.erase(g_queue.begin());
}

size_t queueCount() {
    return g_queue.size();
}

// True when the head entry has been fully notified AND belongs to a relay
// request. A completed PHOTO chunk head does not count: the relay client
// waits for its own entry to reach the front and go out. Loop task only.
bool headSent() {
    return !g_queue.empty() && g_queue.front().sentDone &&
           !g_queue.front().isPhoto;
}

// True when any queued entry is a PHOTO chunk. Loop task only.
bool anyPhoto() {
    for (const QueueEntry &e : g_queue) {
        if (e.isPhoto) return true;
    }
    return false;
}

// Next frame msgId (wraps 255 -> 0). Shared by requests and photo chunks.
// Loop task and host-task callbacks; the relay client and PhotoSender are
// the only callers and both run on the loop task.
uint8_t nextMsgId() {
    const uint8_t id = g_nextMsgId;
    g_nextMsgId = uint8_t(id + 1);  // wraps 255 -> 0
    return id;
}

uint8_t headMsgId() {
    return g_queue.empty() ? 0 : g_queue.front().msgId;
}

bool connected() {
    portENTER_CRITICAL(&g_lock);
    const bool v = g_connected;
    portEXIT_CRITICAL(&g_lock);
    return v;
}

bool subscribed() {
    portENTER_CRITICAL(&g_lock);
    const bool v = g_subscribed;
    portEXIT_CRITICAL(&g_lock);
    return v;
}

uint16_t mtu() {
    portENTER_CRITICAL(&g_lock);
    const uint16_t v = g_mtu;
    portEXIT_CRITICAL(&g_lock);
    return v;
}

void noteActivity() {
    PowerManager::noteActivity();
}

// Disconnect the phone (if linked) and stop advertising. Loop task only.
void disconnect() {
    portENTER_CRITICAL(&g_lock);
    const bool conn = g_connected;
    const uint16_t handle = g_connHandle;
    g_advEnabled = false;
    portEXIT_CRITICAL(&g_lock);

    if (conn && g_server != nullptr) {
        g_server->disconnect(handle);
    }
    if (g_adv != nullptr) {
        g_adv->stop();
    }
    Serial.println("[ble] disconnected by request");
}

// Resume advertising if the link is down and advertising was stopped.
// Loop task only. Used by the calculator CONNECT command.
void ensureAdvertising() {
    portENTER_CRITICAL(&g_lock);
    const bool conn = g_connected;
    const bool enabled = g_advEnabled;
    portEXIT_CRITICAL(&g_lock);
    if (conn || enabled) return;
    restartAdvertising();
}

// Advertising interval window: switch fast -> slow once the window closes,
// and stop entirely once the unlinked timeout expires. Loop task only.
// Call from loop().
void pollAdvertising() {
    portENTER_CRITICAL(&g_lock);
    const bool conn = g_connected;
    const bool enabled = g_advEnabled;
    const uint16_t applied = g_appliedAdvInterval;
    const unsigned long stopMs = g_advStopMs;
    portEXIT_CRITICAL(&g_lock);

    if (!enabled || conn || applied == 0) return;

    // Unlinked for too long: stop advertising to save battery. The
    // calculator CONNECT command restarts it via ensureAdvertising().
    if (millis() >= stopMs) {
        portENTER_CRITICAL(&g_lock);
        g_advEnabled = false;
        portEXIT_CRITICAL(&g_lock);
        if (g_adv != nullptr) g_adv->stop();
        Serial.println("[ble] advertising stopped (unlinked timeout)");
        return;
    }

    const uint16_t want = PowerManager::advInterval();
    if (want != applied) setAdvInterval(want);
}

// Connection parameters: active while a request is queued or the link saw
// recent activity; idle when quiet. Loop task only. Call from loop().
void pollConnParams() {
    portENTER_CRITICAL(&g_lock);
    const bool conn = g_connected;
    portEXIT_CRITICAL(&g_lock);
    if (!conn) return;

    const bool wantIdle = PowerManager::idleAllowed() && g_queue.empty();
    applyConnParams(wantIdle);
}

// Policy + queue pump. Call from loop().
void poll() {
    pollAdvertising();
    pollConnParams();
    pump();
}

}  // namespace BleTransport
