#include <Arduino.h>
#include <algorithm>
#include <CBL2.h>
#include <TIVar.h>

#include "ble_transport.h"
#include "camera.h"
#include "config.h"
#include "credentials.h"
#include "openai_client.h"
#include "photo_sender.h"
#include "program_data.h"
#include "relay_client.h"

namespace {

constexpr int kMaxDataLen = 4096;
constexpr int kHeaderBufferLen = 16;
constexpr int kMaxResponseLines = 72;
constexpr int kResponseWindowLines = 5;
constexpr unsigned long kHeartbeatIntervalMs = 10000;
constexpr unsigned long kProgramSendDelayMs = 300;
constexpr unsigned long kConnectBleTimeoutMs = 20000;
constexpr uint8_t kTiMachineIdComputer = 0x23;
constexpr uint8_t kTiVarTypeProgram = 0x05;
constexpr uint8_t kTiCmdRequestToSend = 0xC9;
constexpr uint8_t kTiCmdAcknowledge = 0x56;
constexpr uint8_t kTiCmdSkip = 0x36;
constexpr uint8_t kTiCmdClearToSend = 0x09;
constexpr uint8_t kTiCmdData = 0x15;
constexpr uint8_t kTiCmdEndOfTransmission = 0x92;
constexpr unsigned long kEotAckTimeoutUs = 5000000UL;  // Calculator may pause while writing flash.

enum class PendingTextCommand : uint8_t {
    None = 0,
    AskFresh = 4,
    Reply = 8,
};

enum CommandId : long {
    kCommandConnect = 1,
    kCommandDisconnect = 2,
    kCommandAskFresh = 4,
    kCommandSnapSolve = 5,
    kCommandScrollDown = 6,
    kCommandScrollUp = 7,
    kCommandReply = 8,
    kCommandShowPreviousResponse = 9,
};

CBL2 cbl;
uint8_t header[kHeaderBufferLen];
uint8_t data[kMaxDataLen];

bool unlocked = false;
bool unlockArmed = false;
bool sendProgramFlag = false;
PendingTextCommand pendingTextCommand = PendingTextCommand::None;
unsigned long lastHeartbeat = 0;
unsigned long sendProgramAt = 0;

// BLE connect wait (calculator CONNECT command).
bool connectBlePending = false;
unsigned long connectBleDeadline = 0;

int currentTopLine = 0;
int totalResponseLines = 0;
String responseLines[kMaxResponseLines];
int previousTopLine = 0;
int previousTotalResponseLines = 0;
String previousResponseLines[kMaxResponseLines];
bool previousResponseAvailable = false;
String previousConversationState = "";
String queuedResponse = "";
bool responseReady = false;

const String &blankResponseLine() {
    static const String line = []() {
        String value;
        value.reserve(SCREEN_WIDTH);
        for (int i = 0; i < SCREEN_WIDTH; i++) {
            value += ' ';
        }
        return value;
    }();
    return line;
}

const String &blankResponseWindow() {
    static const String window = []() {
        String value;
        value.reserve(kResponseWindowLines * SCREEN_WIDTH);
        for (int i = 0; i < kResponseWindowLines; i++) {
            value += blankResponseLine();
        }
        return value;
    }();
    return window;
}

String padDisplayLine(String value) {
    if (value.length() > SCREEN_WIDTH) {
        value = value.substring(0, SCREEN_WIDTH);
    }
    while (value.length() < SCREEN_WIDTH) {
        value += ' ';
    }
    return value;
}

void clearQueuedResponse() {
    queuedResponse = "";
    responseReady = false;
}

void resetPendingTextCommand() {
    pendingTextCommand = PendingTextCommand::None;
}

void resetUnlockedSessionState() {
    resetPendingTextCommand();
    clearQueuedResponse();
}

void swapDisplayLineArrays(String *lhs, String *rhs) {
    for (int i = 0; i < kMaxResponseLines; i++) {
        std::swap(lhs[i], rhs[i]);
    }
}

void saveCurrentResponseAsPrevious() {
    previousTopLine = currentTopLine;
    previousTotalResponseLines = totalResponseLines;
    for (int i = 0; i < kMaxResponseLines; i++) {
        previousResponseLines[i] = responseLines[i];
    }
    previousConversationState = OpenAI::conversationState();
    previousResponseAvailable = previousTotalResponseLines > 0;
}

void acceptUnlock() {
    unlocked = true;
    unlockArmed = true;
    resetUnlockedSessionState();
}

void refreshUnlockWindow() {
    unlockArmed = true;
    resetUnlockedSessionState();
}

void queueResponse(const String &value) {
    queuedResponse = value;
    responseReady = true;
}

void queueError(const String &value) {
    queueResponse("ERR:" + value);
}

void scheduleProgramSend() {
    sendProgramFlag = true;
    sendProgramAt = millis() + kProgramSendDelayMs;
}

bool sendProgramVariableOnce() {
    Serial.println("Sending TIAI program to calculator...");

    const uint16_t contentLen = PROGRAM_DATA_LEN;
    const uint16_t dataLen = contentLen + 2;

    uint8_t rts[13];
    rts[0] = dataLen & 0xFF;
    rts[1] = (dataLen >> 8) & 0xFF;
    rts[2] = kTiVarTypeProgram;
    memset(&rts[3], 0x00, 8);
    memcpy(&rts[3], PROGRAM_NAME, strlen(PROGRAM_NAME));
    rts[11] = 0x00;
    rts[12] = 0x00;

    uint8_t *payload = static_cast<uint8_t *>(malloc(dataLen));
    if (!payload) {
        Serial.println("malloc failed");
        return false;
    }

    payload[0] = contentLen & 0xFF;
    payload[1] = (contentLen >> 8) & 0xFF;
    memcpy(&payload[2], PROGRAM_DATA, contentLen);

    uint8_t txHeader[4];
    uint8_t rxHeader[4];
    uint8_t rxBuffer[64];
    int rxLen = 0;

    cbl.resetLines();

    txHeader[0] = kTiMachineIdComputer;
    txHeader[1] = kTiCmdRequestToSend;
    txHeader[2] = 13;
    txHeader[3] = 0;
    if (cbl.send(txHeader, rts, 13)) {
        Serial.println("RTS failed");
        free(payload);
        return false;
    }

    if (cbl.get(rxHeader, rxBuffer, &rxLen, 64) || rxHeader[1] != kTiCmdAcknowledge) {
        Serial.println("No ACK after RTS");
        free(payload);
        return false;
    }

    if (cbl.get(rxHeader, rxBuffer, &rxLen, 64)) {
        Serial.println("No CTS");
        free(payload);
        return false;
    }

    if (rxHeader[1] == kTiCmdSkip) {
        Serial.println("Calculator rejected transfer");
        free(payload);
        return false;
    }

    if (rxHeader[1] == kTiCmdClearToSend) {
        txHeader[1] = kTiCmdAcknowledge;
        txHeader[2] = 0;
        txHeader[3] = 0;
        cbl.send(txHeader, nullptr, 0);
    }

    txHeader[0] = kTiMachineIdComputer;
    txHeader[1] = kTiCmdData;
    txHeader[2] = dataLen & 0xFF;
    txHeader[3] = (dataLen >> 8) & 0xFF;
    if (cbl.send(txHeader, payload, dataLen)) {
        Serial.println("DATA failed");
        free(payload);
        return false;
    }
    free(payload);

    if (cbl.get(rxHeader, rxBuffer, &rxLen, 64) || rxHeader[1] != kTiCmdAcknowledge) {
        Serial.println("No ACK after DATA");
        return false;
    }

    txHeader[1] = kTiCmdEndOfTransmission;
    txHeader[2] = 0;
    txHeader[3] = 0;
    if (cbl.send(txHeader, nullptr, 0)) {
        Serial.println("EOT failed");
        return false;
    }

    if (cbl.get(rxHeader, rxBuffer, &rxLen, 64, kEotAckTimeoutUs) ||
        rxHeader[1] != kTiCmdAcknowledge) {
        Serial.println("No ACK after EOT (treating as success)");
        return true;
    }

    Serial.println("Program sent OK!");
    return true;
}

void sendProgramVariable() {
    if (sendProgramVariableOnce()) {
        return;
    }

    Serial.println("Program send failed; retrying once...");
    delay(250);
    cbl.resetLines();

    if (!sendProgramVariableOnce()) {
        Serial.println("Program send failed after retry");
    }
}

void clearResponseLines() {
    for (String &line : responseLines) {
        line = blankResponseLine();
    }
    totalResponseLines = 0;
    currentTopLine = 0;
}

void addResponseLine(const String &rawLine) {
    if (totalResponseLines >= kMaxResponseLines) {
        return;
    }

    responseLines[totalResponseLines++] = padDisplayLine(rawLine);
}

void wrapResponseParagraph(String paragraph) {
    if (totalResponseLines >= kMaxResponseLines) {
        return;
    }

    paragraph.replace('\t', ' ');
    paragraph.trim();
    if (paragraph.length() == 0) {
        addResponseLine("");
        return;
    }

    String line = "";
    String word = "";

    auto emitWord = [&](String rawWord) {
        if (totalResponseLines >= kMaxResponseLines) {
            return;
        }

        while (rawWord.length() > SCREEN_WIDTH) {
            if (line.length() > 0) {
                addResponseLine(line);
                line = "";
                if (totalResponseLines >= kMaxResponseLines) {
                    return;
                }
            }
            addResponseLine(rawWord.substring(0, SCREEN_WIDTH));
            rawWord = rawWord.substring(SCREEN_WIDTH);
            if (totalResponseLines >= kMaxResponseLines) {
                return;
            }
        }

        if (rawWord.length() == 0) {
            return;
        }

        if (line.length() == 0) {
            line = rawWord;
        } else if (line.length() + 1 + rawWord.length() <= SCREEN_WIDTH) {
            line += " " + rawWord;
        } else {
            addResponseLine(line);
            line = rawWord;
        }
    };

    for (unsigned int i = 0; i <= paragraph.length(); i++) {
        char c = (i < paragraph.length()) ? paragraph[i] : ' ';
        if (c == ' ') {
            if (word.length() > 0) {
                emitWord(word);
                word = "";
                if (totalResponseLines >= kMaxResponseLines) {
                    break;
                }
            }
        } else {
            word += c;
        }
    }

    if (line.length() > 0 && totalResponseLines < kMaxResponseLines) {
        addResponseLine(line);
    }
}

void setResponse(const String &text) {
    clearResponseLines();

    String paragraph = "";
    for (unsigned int i = 0; i < text.length(); i++) {
        char c = text[i];
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            wrapResponseParagraph(paragraph);
            paragraph = "";
            continue;
        }
        paragraph += c;
    }
    wrapResponseParagraph(paragraph);

    if (totalResponseLines == 0) {
        addResponseLine("");
    }
}

int maxTopLine() {
    return std::max(0, totalResponseLines - kResponseWindowLines);
}

String getPageWindow(int topLine) {
    if (totalResponseLines <= 0) {
        return blankResponseWindow();
    }

    topLine = std::max(0, std::min(topLine, maxTopLine()));

    String window = "";
    for (int i = 0; i < kResponseWindowLines; i++) {
        const int lineIndex = topLine + i;
        if (lineIndex >= 0 && lineIndex < totalResponseLines) {
            window += responseLines[lineIndex];
        } else {
            window += blankResponseLine();
        }
    }
    return window;
}

void queueCurrentWindow() {
    queueResponse(getPageWindow(currentTopLine));
}

void restorePreviousResponse() {
    if (!previousResponseAvailable) {
        queueError("NO PREVIOUS");
        return;
    }

    std::swap(currentTopLine, previousTopLine);
    std::swap(totalResponseLines, previousTotalResponseLines);
    swapDisplayLineArrays(responseLines, previousResponseLines);

    const String currentConversationState = OpenAI::conversationState();
    OpenAI::setConversationState(previousConversationState);
    previousConversationState = currentConversationState;
    previousResponseAvailable = previousTotalResponseLines > 0;

    queueCurrentWindow();
}

void armPendingTextCommand(PendingTextCommand command) {
    pendingTextCommand = command;
    clearQueuedResponse();
}

void cmdConnect() {
    if (BleTransport::connected()) {
        queueResponse("CONNECTED");
        return;
    }
    if (connectBlePending) {
        // Already advertising and waiting; don't queue anything so the
        // TI-BASIC poll loop keeps spinning on "READY" until the link-up
        // handling in loop() delivers the result.
        return;
    }

    BleTransport::ensureAdvertising();
    connectBlePending = true;
    connectBleDeadline = millis() + kConnectBleTimeoutMs;
    // No response queued -- loop() will queue "CONNECTED" or "BLE FAILED".
}

void cmdDisconnect() {
    BleTransport::disconnect();
    queueResponse("DISCONNECTED");
}

// --- Serial console provisioning --------------------------------------------
// Replaces the old WiFi config portal: one line per command on USB CDC.
//   key <value>    save the OpenRouter API key
//   model <id>     save the OpenRouter model id
//   camprof <n>    0=Fast VGA, 1=Balanced SXGA, 2=Sharp UXGA (applied live)
//   recap <0|1>    repeat the image text before the answer
//   photo          snap-solve now: capture, relay, stream the photo copy.
//                  Bench testing without a calculator; prints the answer.
//   status         print stored settings and link state
//   help           list the commands
constexpr size_t kConsoleLineMax = 256;
char consoleLine[kConsoleLineMax];
size_t consoleLen = 0;

void cmdSnapSolve();

String consoleTrim(const String &value) {
    int end = value.length();
    while (end > 0 && (value[end - 1] == ' ' || value[end - 1] == '\t')) end--;
    return value.substring(0, end);
}

void runConsoleCommand(const char *line) {
    while (*line == ' ' || *line == '\t') line++;
    const char *split = line;
    while (*split != '\0' && *split != ' ' && *split != '\t') split++;
    String cmd(line, split - line);
    while (*split == ' ' || *split == '\t') split++;
    const String rest = consoleTrim(String(split));
    cmd.toLowerCase();

    if (cmd == "key") {
        if (rest.length() == 0) {
            Serial.println("usage: key <openrouter-key>");
            return;
        }
        Credentials::setApiKey(rest);
        Serial.printf("OK apikey_len=%d\n", (int)Credentials::getAPIKey().length());
    } else if (cmd == "model") {
        if (rest.length() == 0) {
            Serial.println("usage: model <model-id>");
            return;
        }
        Credentials::setModel(rest);
        Serial.printf("OK model='%s'\n", Credentials::getModel().c_str());
    } else if (cmd == "camprof") {
        const long p = rest.length() > 0 ? rest.toInt() : -1;
        if (p < 0 || p > 2) {
            Serial.println("usage: camprof <0=VGA|1=SXGA|2=UXGA>");
            return;
        }
        Credentials::setCameraProfile((uint8_t)p);
        Camera::applyQualityProfile((uint8_t)p);  // live apply, no reboot
        Serial.printf("OK camprof=%d\n", (int)p);
    } else if (cmd == "recap") {
        const long v = rest.length() > 0 ? rest.toInt() : -1;
        if (v != 0 && v != 1) {
            Serial.println("usage: recap <0|1>");
            return;
        }
        Credentials::setPhotoRecapEnabled(v == 1);
        Serial.printf("OK recap=%d\n", (int)v);
    } else if (cmd == "photo") {
        Serial.println("[console] snap-solve");
        cmdSnapSolve();
        // No calculator attached: show the answer on the console instead.
        // The photo copy streams to the phone after this returns.
        Serial.println("answer:");
        Serial.println(getPageWindow(0));
    } else if (cmd == "status") {
        Serial.printf("status: apikey_len=%d model='%s' camprof=%u recap=%d ble=%d heap=%u\n",
                      (int)Credentials::getAPIKey().length(),
                      Credentials::getModel().c_str(),
                      (unsigned)Credentials::cameraQualityProfile(),
                      (int)Credentials::photoRecapEnabled(),
                      BleTransport::connected() ? (BleTransport::subscribed() ? 2 : 1) : 0,
                      (unsigned)ESP.getFreeHeap());
    } else if (cmd == "help") {
        Serial.println("commands:");
        Serial.println("  key <value>    save the OpenRouter API key");
        Serial.println("  model <id>     save the OpenRouter model id");
        Serial.println("  camprof <n>    0=Fast VGA, 1=Balanced SXGA, 2=Sharp UXGA");
        Serial.println("  recap <0|1>    repeat image text before the answer");
        Serial.println("  photo          snap-solve now (bench test, prints the answer)");
        Serial.println("  status         print settings and link state");
    } else {
        Serial.printf("unknown command '%s'; try help\n", cmd.c_str());
    }
}

void pollConsole() {
    while (Serial.available() > 0) {
        const char c = static_cast<char>(Serial.read());
        if (c == '\n' || c == '\r') {
            if (consoleLen > 0) {
                consoleLine[consoleLen] = '\0';
                runConsoleCommand(consoleLine);
                consoleLen = 0;
            }
        } else if (consoleLen + 1 < kConsoleLineMax) {
            consoleLine[consoleLen++] = c;
        }
        // Overlong lines truncate at kConsoleLineMax - 1.
    }
}

void cmdSnapSolve() {
    // Capture the largest image that fits the relay envelope budget (the
    // cap is MTU-aware; the ladder steps down to 96x96 if the link is
    // forced to a small MTU).
    const size_t budget = OpenAI::visionImageBudget();
    String imageBase64 = Camera::captureBase64Fit(budget);
    if (imageBase64.length() == 0) {
        queueError("CAMERA FAIL");
        return;
    }

    Serial.println("Sending to OpenAI vision...");
    setResponse(OpenAI::solveImage(imageBase64));
    queueCurrentWindow();

    // Full-resolution copy for the phone: the relayed image is downscaled
    // to fit the request cap, so capture at the photo preset and stream it
    // to the app in chunks. The answer is already on the calculator screen;
    // the photo transfer follows in loop().
    const String photoB64 =
        Camera::captureBase64At(PHOTO_FRAMESIZE, PHOTO_JPEG_QUALITY);
    if (photoB64.length() > 0) {
        PhotoSender::start(photoB64);
    } else {
        Serial.println("[photo] capture failed; skipping phone copy");
    }
}

void cmdScrollDown() {
    if (totalResponseLines <= 0) {
        queueError("NO RESPONSE");
        return;
    }

    if (currentTopLine < maxTopLine()) {
        currentTopLine++;
    }
    queueCurrentWindow();
}

void cmdScrollUp() {
    if (totalResponseLines <= 0) {
        queueError("NO RESPONSE");
        return;
    }

    if (currentTopLine > 0) {
        currentTopLine--;
    }
    queueCurrentWindow();
}

void handleTextPrompt(const String &text, bool isReply) {
    if (text.length() == 0) {
        queueError("EMPTY PROMPT");
        return;
    }

    Serial.printf("%s received (%u chars)\n",
                  isReply ? "Reply" : "Prompt",
                  text.length());
    if (isReply) {
        saveCurrentResponseAsPrevious();
    }
    setResponse(isReply ? OpenAI::reply(text) : OpenAI::ask(text));
    queueCurrentWindow();
}

void dispatchUnlockedCommand(long value) {
    switch (value) {
        case kCommandConnect:
            cmdConnect();
            break;
        case kCommandDisconnect:
            cmdDisconnect();
            break;
        case kCommandAskFresh:
            armPendingTextCommand(PendingTextCommand::AskFresh);
            break;
        case kCommandSnapSolve:
            cmdSnapSolve();
            break;
        case kCommandScrollDown:
            cmdScrollDown();
            break;
        case kCommandScrollUp:
            cmdScrollUp();
            break;
        case kCommandReply:
            armPendingTextCommand(PendingTextCommand::Reply);
            break;
        case kCommandShowPreviousResponse:
            restorePreviousResponse();
            break;
        default:
            queueError("UNKNOWN CMD");
            break;
    }
}

void handleInboundCommandValue(long value, const char *sourceLabel) {
    if (!unlocked) {
        if (value == PASSWORD) {
            acceptUnlock();
        } else {
            scheduleProgramSend();
        }
        return;
    }

    if (value == PASSWORD) {
        refreshUnlockWindow();
        return;
    }

    if (!unlockArmed) {
        Serial.printf("%s command %ld without fresh unlock -> sending program\n",
                      sourceLabel, value);
        scheduleProgramSend();
        return;
    }

    unlockArmed = false;
    dispatchUnlockedCommand(value);
}

}  // namespace

int onReceived(uint8_t type, enum Endpoint model, int datalen) {
    Serial.printf("RX: type=0x%02X len=%d\n", type, datalen);

    if (type == 0x00) {
        const long value = static_cast<long>(TIVar::realToFloat8x(data, model));
        handleInboundCommandValue(value, "Numeric");
        return 0;
    }

    if (type == 0x01) {
        const int listSize = TIVar::sizeWordToInt(&data[0]);
        if (listSize < 1) {
            return 0;
        }
        const long value = static_cast<long>(TIVar::realToFloat8x(&data[2], model));
        handleInboundCommandValue(value, "List");
        return 0;
    }

    if (type == 0x04) {
        const String text = TIVar::strVarToString8x(data, model);
        if (!unlocked) {
            scheduleProgramSend();
            return 0;
        }

        const PendingTextCommand command = pendingTextCommand;
        resetPendingTextCommand();

        if (command == PendingTextCommand::Reply) {
            handleTextPrompt(text, true);
        } else {
            handleTextPrompt(text, false);
        }
    }

    return 0;
}

int onRequest(uint8_t type, enum Endpoint model, int *headerLen, int *dataLen, data_callback *dcb) {
    if (type != VarTypes82::VarString) {
        Serial.printf("REQ: unsupported type=0x%02X\n", type);
        return -1;
    }

    if (!responseReady) {
        queueResponse("READY");
    }

    const String toSend = queuedResponse;
    clearQueuedResponse();

    const int len = TIVar::stringToStrVar8x(toSend.c_str(), data, model);
    if (len < 0) {
        Serial.println("REQ: failed to encode string response");
        return -1;
    }

    memset(header, 0, sizeof(header));
    TIVar::intToSizeWord(len, header);
    header[2] = VarTypes82::VarString;
    header[3] = 0xAA;
    header[4] = 0x00;
    *headerLen = 13;
    *dataLen = len;
    *dcb = nullptr;

    Serial.printf("REQ: send len=%d\n", len);
    return 0;
}

void setup() {
    Serial.begin(115200);
    // Battery power: run the CPU at 80 MHz (PowerManager policy). BLE,
    // CBL2, and the camera XCLK do not depend on the CPU clock.
    setCpuFrequencyMhz(PowerManager::kCpuMhz);
    delay(3000);
    Serial.println("\n=== TI-84 AI Firmware ===");
    Serial.printf("CPU: %lu MHz\n", (unsigned long)ESP.getCpuFreqMHz());
    // Reset reason diagnostics: 4 = task WDT, 5 = WDT, 7 = brownout,
    // 13 = CPU lockup. A light-sleep entry hang shows up as a WDT reset.
    Serial.printf("Reset reason: %d\n", (int)esp_reset_reason());
    Serial.printf("PIN_TIP=%d, PIN_RING=%d\n", PIN_TIP, PIN_RING);
    Serial.flush();

    Serial.println("Loading credentials...");
    Credentials::load();
    Camera::applyQualityProfile(Credentials::cameraQualityProfile());
    Serial.println("Camera init deferred until first photo.");

    BleTransport::begin();

    cbl.setLines(PIN_TIP, PIN_RING);
    cbl.resetLines();
    cbl.setupCallbacks(header, data, kMaxDataLen, onReceived, onRequest);

    // Battery: no WiFi AP and no portal at all. A board without an API key
    // is provisioned once over the serial console (key <value>, see help).
    if (!Credentials::hasApiKey()) {
        Serial.println("No API key stored. Provision over serial: key <value> (help).");
    } else {
        Serial.println("API key loaded. BLE relay mode.");
    }

    Serial.println("Ready. Waiting for calculator...");
}

void loop() {
    cbl.eventLoopTick(true);
    pollConsole();

    // Keep the transport pumping outside blocking calls: advertising policy,
    // connection params, and the request queue.
    BleTransport::poll();
    // Drop completed PHOTO chunk heads and queue the next ones. Runs before
    // the relay poll so queue ownership stays unambiguous.
    PhotoSender::poll();
    if (RelayClient::busy()) {
        // A request is in flight outside OpenAI::runRequest; drive it so it
        // can finish, resend while deferred, or time out. The RTC syncs from
        // the "t" field of any response, so there is no connect-edge time
        // request any more.
        RelayClient::poll();
    }

    const unsigned long now = millis();
    if (now - lastHeartbeat >= kHeartbeatIntervalMs) {
        lastHeartbeat = now;
        Serial.printf("[%lus] alive, unlocked=%d ble=%d pending=%d\n",
                      now / 1000, unlocked,
                      BleTransport::connected() ? (BleTransport::subscribed() ? 2 : 1) : 0,
                      connectBlePending ? 1 : 0);
    }

    if (connectBlePending) {
        if (BleTransport::connected()) {
            connectBlePending = false;
            queueResponse("CONNECTED");
        } else if (millis() > connectBleDeadline) {
            connectBlePending = false;
            queueError("BLE FAILED");
        }
    }

    if (sendProgramFlag && millis() >= sendProgramAt) {
        sendProgramFlag = false;
        Serial.println(">>> sendProgramFlag! Sending program...");
        sendProgramVariable();
    }

    // Battery: deinit the camera after idle, then light-sleep between polls
    // when nothing is in flight.
    Camera::sleepIfIdle(now);
    const bool idleNow = !RelayClient::busy() && !connectBlePending &&
                         !sendProgramFlag;
    if (PowerManager::sleepAllowed(idleNow)) {
        PowerManager::microSleep();
    }
}
