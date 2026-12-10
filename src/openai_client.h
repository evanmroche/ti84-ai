#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>

#include "ble_protocol.h"
#include "ble_transport.h"
#include "config.h"
#include "credentials.h"
#include "relay_client.h"

namespace OpenAI {

namespace {

// Includes reasoning tokens, so keep headroom above the visible answer length.
constexpr uint16_t kMaxOutputTokens = 4096;
constexpr int kTransportErrorCode = -1;
constexpr size_t kResponseParseSlack = 4096;
constexpr size_t kErrorParseSlack = 2048;
constexpr char kDefaultVisionPrompt[] = "Read the image and answer.";
// Largest relay request message (frame_codec.h request cap).
constexpr size_t kMaxRequestBytes = frame::kMaxRequestBytes;
// Fixed cost of wrapping a vision body in the relay envelope: the JSON
// wrapper (~214 B + API key), the body skeleton (~225 B + model), quote
// doubling from escaping (~64 B), and safety slack. runRequest's cap check
// is the final guard; this estimate only sizes the camera capture.
constexpr size_t kVisionEnvelopeOverhead = 214 + 225 + 64 + 128;

struct RequestOptions {
    String userMessage;
    String imageBase64;
    String instructions;
    bool isVision = false;
    bool includePreviousResponse = false;
    bool updateConversationState = false;
};

struct RequestResult {
    int httpCode = kTransportErrorCode;
    String rawBody = "";
    ble::ErrCode relayErr = ble::ErrCode::kNone;  // relay-side failure code
    bool tooLong = false;          // response exceeded the 4 KB response cap
    bool requestTooLarge = false;  // envelope exceeded the request cap
};

// OpenRouter has no server-side conversation storage, so keep the last
// user/assistant exchange locally and resend it as message history.
String historyUser = "";
String historyAssistant = "";

void appendJsonString(String &out, const String &value) {
    out += '"';
    for (unsigned int i = 0; i < value.length(); i++) {
        const char c = value[i];
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                out += c;
                break;
        }
    }
    out += '"';
}

bool shouldStoreResponse(const RequestOptions &options) {
    return !options.isVision && options.updateConversationState;
}

bool shouldUseHistory(const RequestOptions &options) {
    return options.includePreviousResponse &&
           (historyUser.length() > 0 || historyAssistant.length() > 0);
}

String buildVisionInstructions() {
    String instructions = CAMERA_PROMPT;
    if (Credentials::photoRecapEnabled()) {
        instructions += CAMERA_RECAP_SUFFIX;
    }
    return instructions;
}

// Largest base64 image (chars) that still fits the relay request cap for
// the snap-solve path. Camera::captureBase64Fit re-captures smaller until
// the image fits this budget. The cap is MTU-aware: the 256-fragment
// ceiling (uint8 fragIndex) binds at low MTU, and a forced MTU-23 link
// shrinks the budget to 4352 bytes, stepping the ladder down gracefully.
// While disconnected the preferred MTU is assumed: the image is captured
// now and sent once the link is up.
size_t visionImageBudgetFor(const String &instructions, const String &prompt) {
    const size_t linkMtu = BleTransport::connected()
                               ? (size_t)BleTransport::mtu()
                               : (size_t)ble::kPreferredMtu;
    const size_t cap = frame::maxRequestBytesForMtu(linkMtu);
    const size_t fixed = kVisionEnvelopeOverhead +
                         Credentials::getAPIKey().length() +
                         Credentials::getModel().length() +
                         instructions.length() + prompt.length();
    return fixed < cap ? cap - fixed : 0;
}

void addTextMessage(JsonArray messages, const char *role, const String &text) {
    JsonObject message = messages.createNestedObject();
    message["role"] = role;
    message["content"] = text;
}

String buildTextRequestBody(const RequestOptions &options) {
    const String model = Credentials::getModel();
    const size_t capacity =
        1536 + options.instructions.length() + options.userMessage.length() +
        historyUser.length() + historyAssistant.length();
    DynamicJsonDocument doc(capacity);

    doc["model"] = model;
    doc["max_tokens"] = kMaxOutputTokens;
    doc["reasoning"]["effort"] = OPENAI_REASONING_EFFORT;

    JsonArray messages = doc.createNestedArray("messages");
    addTextMessage(messages, "system", options.instructions);
    if (shouldUseHistory(options)) {
        addTextMessage(messages, "user", historyUser);
        addTextMessage(messages, "assistant", historyAssistant);
    }
    addTextMessage(messages, "user", options.userMessage);

    String body;
    body.reserve(capacity);
    serializeJson(doc, body);
    return body;
}

String buildVisionRequestBody(const RequestOptions &options) {
    // This path is intentionally manual. Fully materializing the image request in
    // ArduinoJson would duplicate a very large base64 string in RAM, which makes
    // TLS uploads noticeably less reliable on the ESP32. The text-only path can
    // use ArduinoJson safely because those payloads stay small.
    const String model = Credentials::getModel();
    const String prompt = options.userMessage.length() > 0
        ? options.userMessage
        : String(kDefaultVisionPrompt);

    String body;
    // Reserve once so we do not keep reallocating while appending a 100KB+ image.
    body.reserve(model.length() + options.instructions.length() + prompt.length() +
                 options.imageBase64.length() + 384);
    body += "{\"model\":";
    appendJsonString(body, model);
    body += ",\"messages\":[{\"role\":\"system\",\"content\":";
    appendJsonString(body, options.instructions);
    body += "},{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":";
    appendJsonString(body, prompt);
    body += "},{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64,";
    body += options.imageBase64;
    body += "\"}}]}],\"max_tokens\":";
    body += String(kMaxOutputTokens);
    body += ",\"reasoning\":{\"effort\":";
    appendJsonString(body, OPENAI_REASONING_EFFORT);
    body += "}}";
    return body;
}

String buildRequestBody(const RequestOptions &options) {
    return options.isVision ? buildVisionRequestBody(options)
                            : buildTextRequestBody(options);
}

String extractOutputText(const String &rawResponse) {
    DynamicJsonDocument doc(rawResponse.length() + kResponseParseSlack);
    const DeserializationError err = deserializeJson(doc, rawResponse);
    if (err) {
        // Surface the reason (NoMemory vs truncated JSON) so the calculator
        // screen and serial log identify the cause without extra tooling.
        Serial.printf("Response parse failed: %s (len=%u)\n",
                      err.c_str(), (unsigned)rawResponse.length());
        Serial.println(rawResponse.substring(0, 300));
        return "Error: malformed (" + String(err.c_str()) + ")";
    }

    // Chat completions: choices[0].message.content. Some models return content
    // as an array of parts, so handle both shapes.
    JsonVariant contentVariant = doc["choices"][0]["message"]["content"];
    if (contentVariant.is<const char *>()) {
        const char *text = contentVariant.as<const char *>();
        return text[0] != '\0' ? String(text) : String("Error: no content in response");
    }

    JsonArray parts = contentVariant.as<JsonArray>();
    if (parts.isNull()) {
        return "Error: no content in response";
    }

    String content;
    for (JsonObject part : parts) {
        const char *text = part["text"] | "";
        if (text[0] != '\0') {
            content += text;
        }
    }

    return content.length() > 0 ? content : String("Error: no content in response");
}

String buildConversationState() {
    String state;
    state.reserve(historyUser.length() + historyAssistant.length() + 32);
    state += "{\"u\":";
    appendJsonString(state, historyUser);
    state += ",\"a\":";
    appendJsonString(state, historyAssistant);
    state += "}";
    return state;
}

void restoreConversationState(const String &state) {
    StaticJsonDocument<64> filter;
    filter["u"] = true;
    filter["a"] = true;

    DynamicJsonDocument doc(state.length() + kErrorParseSlack);
    if (deserializeJson(doc, state, DeserializationOption::Filter(filter))) {
        historyUser = "";
        historyAssistant = "";
        return;
    }

    historyUser = doc["u"] | "";
    historyAssistant = doc["a"] | "";
}

void storeConversationState(const String &userMessage, const String &assistantResponse) {
    historyUser = userMessage;
    historyAssistant = assistantResponse;
}

String extractErrorMessage(const String &rawResponse) {
    DynamicJsonDocument doc(rawResponse.length() + kErrorParseSlack);
    const DeserializationError err = deserializeJson(doc, rawResponse);
    if (err) {
        return rawResponse.substring(0, 200);
    }

    const char *errorMessage = doc["error"]["message"] | nullptr;
    if (errorMessage && errorMessage[0] != '\0') {
        return String(errorMessage);
    }

    const char *message = doc["message"] | nullptr;
    if (message && message[0] != '\0') {
        return String(message);
    }

    return rawResponse.substring(0, 200);
}

RequestResult runRequest(const String &body, const String &apiKey) {
    RequestResult result;

    // Wait for any in-flight request to finish before queueing this one.
    const unsigned long waitStart = millis();
    while (RelayClient::busy() && millis() - waitStart < 20000) {
        BleTransport::poll();
        RelayClient::poll();
        delay(5);
    }

    const String url = "https://" + String(OPENAI_HOST) + String(OPENAI_PATH);
    const String id = RelayClient::newId();

    // Build the relay envelope. The chat-completions body is embedded as a
    // JSON string value, so appendJsonString escapes quotes and backslashes.
    String env;
    env.reserve(body.length() + 512);
    env += "{\"v\":1,\"id\":\"";
    env += id;
    env += "\",\"method\":\"POST\",\"url\":\"";
    env += url;
    env += "\",\"headers\":{\"Content-Type\":\"application/json\",";
    env += "\"Authorization\":\"Bearer ";
    env += apiKey;
    env += "\"},\"body\":";
    appendJsonString(env, body);
    env += ",\"b64\":false,\"timeoutMs\":";
    env += String(ble::kTimeoutMs);
    env += "}";

    Serial.printf("[relay] sending id=%s env=%u bytes\n",
                  id.c_str(), (unsigned)env.length());

    const RelayClient::SendResult sr =
        RelayClient::send(id, (const uint8_t *)env.c_str(), env.length());
    if (sr == RelayClient::SendResult::kTooLarge) {
        result.requestTooLarge = true;
        return result;
    }
    if (sr == RelayClient::SendResult::kBusy) {
        result.rawBody = "relay busy";
        return result;
    }
    env = "";  // the queue entry holds its own copy now

    // Block until the phone delivers a terminal outcome. The relay state
    // machine (retries, deferred resends, clock sync) runs inside these polls.
    // Light-sleep between polls once the request is fully sent; keep polling
    // fast while frames are still streaming.
    RelayClient::Result r;
    for (;;) {
        BleTransport::poll();
        r = RelayClient::poll();
        if (r.received) break;
        if (PowerManager::sleepAllowed(BleTransport::headSent())) {
            PowerManager::microSleep();
        } else {
            delay(5);
        }
    }

    Serial.printf("[relay] done id=%s msgId=%u err=%s status=%d bodyLen=%u tooLong=%d\n",
                  r.id.c_str(), (unsigned)r.msgId, ble::errName(r.err), r.status,
                  (unsigned)r.body.length(), r.tooLong ? 1 : 0);

    result.relayErr = r.err;
    result.tooLong = r.tooLong;
    if (r.err == ble::ErrCode::kNone) {
        // Done. HTTP errors are NOT relay errors: they arrive here with the
        // status set and the body holding the error JSON.
        result.httpCode = r.status;
        result.rawBody = r.body;
    } else {
        result.rawBody = r.body;
    }
    return result;
}

}  // namespace

// Base64 budget (chars) for the snap-solve image; pass it to
// Camera::captureBase64Fit(). The cap is MTU-aware: 32 KB requests on a
// healthy link let full-size documents through; a forced MTU-23 link
// shrinks the budget and the camera ladder steps down instead.
size_t visionImageBudget() {
    return visionImageBudgetFor(buildVisionInstructions(),
                                String(kDefaultVisionPrompt));
}

void clearConversation() {
    historyUser = "";
    historyAssistant = "";
    Serial.println("Conversation cleared");
}

String conversationState() {
    return buildConversationState();
}

void setConversationState(const String &state) {
    restoreConversationState(state);
}

String chat(const String &userMessage,
            const String &imageBase64 = "",
            bool includeHistory = false,
            bool updateTextHistory = false) {
    const String apiKey = Credentials::getAPIKey();
    if (apiKey.length() == 0) {
        return "Error: No API key configured";
    }

    RequestOptions options;
    options.userMessage = userMessage;
    options.imageBase64 = imageBase64;
    options.includePreviousResponse = includeHistory;
    options.updateConversationState = updateTextHistory;
    options.isVision = imageBase64.length() > 0;
    options.instructions = options.isVision ? buildVisionInstructions() : String(SYSTEM_PROMPT);

    RequestResult result;
    {
        // Scoped so the (potentially large) request body is freed before the
        // response JSON document is allocated.
        const String body = buildRequestBody(options);
        result = runRequest(body, apiKey);
    }
    // Free the vision payload copy too; it is not needed after the request.
    options.imageBase64 = "";

    String response;
    if (result.requestTooLarge) {
        response = "REQUEST TOO LARGE";
        Serial.println(response);
    } else if (result.tooLong) {
        response = "RESPONSE TOO LONG";
    } else if (result.relayErr == ble::ErrCode::kTimeout) {
        response = "RELAY TIMEOUT";
    } else if (result.relayErr == ble::ErrCode::kNetwork) {
        response = "PHONE NET ERROR";
    } else if (result.relayErr == ble::ErrCode::kNotAllowed) {
        response = "HOST NOT ALLOWED";
    } else if (result.relayErr == ble::ErrCode::kTooLarge) {
        // The phone found the request or the response over its cap.
        response = "TOO LARGE";
    } else if (result.relayErr == ble::ErrCode::kBadRequest) {
        response = "RELAY BAD REQUEST";
    } else if (result.httpCode == 200) {
        response = extractOutputText(result.rawBody);

        if (shouldStoreResponse(options)) {
            storeConversationState(options.userMessage, response);
        }
    } else if (result.httpCode > 0) {
        response = "API error " + String(result.httpCode) + ": " +
                   extractErrorMessage(result.rawBody);
        Serial.println(response);
    } else {
        // The relay could not accept the request (busy or queue full).
        response = "RELAY BUSY";
        Serial.println(response);
    }

    return response;
}

String ask(const String &prompt) {
    clearConversation();
    return chat(prompt, "", false, true);
}

String reply(const String &prompt) {
    return chat(prompt, "", true, true);
}

String solveImage(const String &imageBase64) {
    return chat("", imageBase64, false, false);
}

}  // namespace OpenAI
