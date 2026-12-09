#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

#include "config.h"
#include "wifi_manager.h"

namespace OpenAI {

namespace {

// Includes reasoning tokens, so keep headroom above the visible answer length.
constexpr uint16_t kMaxOutputTokens = 4096;
constexpr unsigned long kWifiReconnectDelayMs = 250;
constexpr unsigned long kTransportRetryDelayMs = 300;
constexpr unsigned long kWifiReconnectTimeoutMs = 10000;
constexpr uint16_t kHttpConnectTimeoutMs = 15000;
constexpr uint32_t kHttpRequestTimeoutMs = 60000;
constexpr size_t kResponseParseSlack = 4096;
constexpr size_t kErrorParseSlack = 2048;
constexpr char kDefaultVisionPrompt[] = "Read the image and answer.";

struct RequestOptions {
    String userMessage;
    String imageBase64;
    String instructions;
    bool isVision = false;
    bool includePreviousResponse = false;
    bool updateConversationState = false;
};

struct RequestResult {
    int httpCode = HTTPC_ERROR_CONNECTION_REFUSED;
    String rawBody = "";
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
    if (WifiManager::photoRecapEnabled()) {
        instructions += CAMERA_RECAP_SUFFIX;
    }
    return instructions;
}

void logDnsState(const char *prefix) {
    Serial.printf("%s dns1=%s dns2=%s\n",
                  prefix,
                  WiFi.dnsIP(0).toString().c_str(),
                  WiFi.dnsIP(1).toString().c_str());
}

bool ensureOpenAIHostResolves() {
    IPAddress resolved;
    if (WiFi.hostByName(OPENAI_HOST, resolved)) {
        Serial.printf("DNS OK: %s -> %s\n", OPENAI_HOST, resolved.toString().c_str());
        return true;
    }

    logDnsState("DNS fail:");
    Serial.println("Reconnecting WiFi to recover DNS...");
    WifiManager::disconnect();
    delay(kWifiReconnectDelayMs);
    if (!WifiManager::connect(kWifiReconnectTimeoutMs)) {
        return false;
    }

    if (WiFi.hostByName(OPENAI_HOST, resolved)) {
        Serial.printf("DNS OK after reconnect: %s -> %s\n",
                      OPENAI_HOST, resolved.toString().c_str());
        return true;
    }

    logDnsState("DNS still failing:");
    return false;
}

void addTextMessage(JsonArray messages, const char *role, const String &text) {
    JsonObject message = messages.createNestedObject();
    message["role"] = role;
    message["content"] = text;
}

String buildTextRequestBody(const RequestOptions &options) {
    const String model = WifiManager::getModel();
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
    const String model = WifiManager::getModel();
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

    WiFiClientSecure client;
    client.setInsecure();
    client.setHandshakeTimeout(30);
    // Vision + reasoning responses can take a while before the first body
    // byte arrives. A short socket read timeout truncates the body and the
    // truncated JSON fails to parse ("malformed response").
    client.setTimeout(90);

    HTTPClient http;
    const String url = "https://" + String(OPENAI_HOST) + String(OPENAI_PATH);
    if (!http.begin(client, url)) {
        result.rawBody = "begin failed";
        return result;
    }

    http.setReuse(false);
    http.setConnectTimeout(kHttpConnectTimeoutMs);
    http.setTimeout(kHttpRequestTimeoutMs);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Authorization", "Bearer " + apiKey);

    result.httpCode = http.POST(body);
    if (result.httpCode > 0) {
        result.rawBody = http.getString();
    } else {
        result.rawBody = http.errorToString(result.httpCode);
    }
    http.end();

    Serial.printf("API result code: %d\n", result.httpCode);
    return result;
}

RequestResult runRequestWithRetry(const String &body, const String &apiKey) {
    RequestResult result = runRequest(body, apiKey);
    if (result.httpCode > 0) {
        return result;
    }

    Serial.printf("Transport error %d. Retrying once...\n", result.httpCode);
    delay(kTransportRetryDelayMs);
    WifiManager::disconnect();
    delay(kWifiReconnectDelayMs);
    WifiManager::connect(kWifiReconnectTimeoutMs);
    ensureOpenAIHostResolves();
    return runRequest(body, apiKey);
}

}  // namespace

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
    if (!WifiManager::isConnected()) {
        return "Error: WiFi not connected";
    }

    const String apiKey = WifiManager::getAPIKey();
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

    if (!ensureOpenAIHostResolves()) {
        return "DNS ERROR";
    }

    RequestResult result;
    {
        // Scoped so the (potentially large) request body is freed before the
        // response JSON document is allocated.
        const String body = buildRequestBody(options);
        result = runRequestWithRetry(body, apiKey);
    }
    // Free the vision payload copy too; it is not needed after the request.
    options.imageBase64 = "";

    String response;
    if (result.httpCode == 200) {
        response = extractOutputText(result.rawBody);

        if (shouldStoreResponse(options)) {
            storeConversationState(options.userMessage, response);
        }
    } else if (result.httpCode > 0) {
        response = "API error " + String(result.httpCode) + ": " +
                   extractErrorMessage(result.rawBody);
        Serial.println(response);
    } else {
        if (result.rawBody == "connection refused") {
            response = "DNS/NET ERROR";
        } else {
            response = "HTTP error " + String(result.httpCode) + ": " + result.rawBody;
        }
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
