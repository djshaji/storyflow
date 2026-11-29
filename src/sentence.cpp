#include "sentence.hpp"

#include <json-glib/json-glib.h>

#include <memory>
#include <string_view>
#include <utility>

namespace {
constexpr guint response_timeout_seconds = 90;

struct Request {
    SoupMessage* message;
    SentenceClient::Callback callback;
    bool show_model_response;

    ~Request() { g_object_unref(message); }
};

std::string continuation(std::string_view text) {
    const auto first_text = text.find_first_not_of(" \t\r\n");
    if (first_text == text.npos)
        return {};
    const auto previous_line = text.find_last_of("\r\n", first_text);
    if (previous_line != text.npos)
        text.remove_prefix(previous_line + 1);
    return std::string(text.substr(0, text.find_last_not_of(" \t\r\n") + 1));
}

const char* response_text(JsonObject* object, const char* field) {
    auto* node = object ? json_object_get_member(object, field) : nullptr;
    return node && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING
        ? json_node_get_string(node)
        : nullptr;
}

void print_model_text(const char* label, std::string_view text) {
    if (text.empty())
        return;
    auto* valid = g_utf8_make_valid(text.data(), text.size());
    std::string printable;
    for (const char* character = valid; *character;) {
        const auto value = g_utf8_get_char(character);
        const char* next = g_utf8_next_char(character);
        if (!g_unichar_iscntrl(value) || value == '\n' || value == '\t')
            printable.append(character, next);
        character = next;
    }
    g_printerr("[Local AI] %s:\n%s\n", label, printable.c_str());
    g_free(valid);
}

void finished(GObject* source, GAsyncResult* result, gpointer data) {
    std::unique_ptr<Request> request(static_cast<Request*>(data));
    GError* error = nullptr;
    auto* bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &error);
    if (!bytes) {
        const bool cancelled = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        const bool timed_out = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
        if (request->show_model_response && error)
            print_model_text("Request ended", error->message);
        g_clear_error(&error);
        if (!cancelled) {
            request->callback({}, timed_out
                ? "The local model timed out"
                : "Could not reach the local llama.cpp server");
        }
        return;
    }
    const auto status = soup_message_get_status(request->message);
    gsize size = 0;
    const auto* body = static_cast<const char*>(g_bytes_get_data(bytes, &size));
    if (request->show_model_response) {
        g_printerr("[Local AI] HTTP %u\n", status);
        if (size > 0)
            print_model_text("Response body", std::string_view(body, size));
    }
    if (status != SOUP_STATUS_OK) {
        g_bytes_unref(bytes);
        request->callback({}, "Local server returned HTTP " + std::to_string(status));
        return;
    }

    auto* parser = json_parser_new();
    std::string sentence;
    bool valid = size > 0 && size <= 65536 &&
                 json_parser_load_from_data(parser, body, size, nullptr);
    if (valid) {
        auto* root = json_parser_get_root(parser);
        auto* object = JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : nullptr;
        const auto* content = response_text(object, "content");
        if (request->show_model_response) {
            if (const auto* reasoning = response_text(object, "reasoning_content"))
                print_model_text("Reasoning", reasoning);
            if (content)
                print_model_text("Response", content);
        }
        valid = content && g_utf8_validate(content, -1, nullptr);
        if (valid)
            sentence = continuation(content);
    }
    g_object_unref(parser);
    g_bytes_unref(bytes);
    if (!valid)
        request->callback({}, "Invalid reply from the local server");
    else if (sentence.empty())
        request->callback({}, "The local model returned no text");
    else
        request->callback(std::move(sentence), {});
}
}

SentenceClient::SentenceClient() : session_(soup_session_new()) {
    auto* resolver = g_simple_proxy_resolver_new(nullptr, nullptr);
    soup_session_set_proxy_resolver(session_, resolver);
    soup_session_set_timeout(session_, response_timeout_seconds);
    g_object_unref(resolver);
}

SentenceClient::~SentenceClient() {
    soup_session_abort(session_);
    g_object_unref(session_);
}

void SentenceClient::request(unsigned port, const std::string& prompt, GCancellable* cancellable,
                             bool show_model_response, Callback callback) {
    const auto url = "http://127.0.0.1:" + std::to_string(port) + "/completion";
    auto* message = soup_message_new("POST", url.c_str());
    soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);

    auto* json = json_object_new();
    json_object_set_string_member(json, "prompt", prompt.c_str());
    json_object_set_int_member(json, "n_predict", 64);
    json_object_set_boolean_member(json, "stream", FALSE);
    auto* root = json_node_new(JSON_NODE_OBJECT);
    json_node_take_object(root, json);
    auto* serialized = json_to_string(root, FALSE);
    if (show_model_response) {
        g_printerr("[Local AI] POST %s\n", url.c_str());
        print_model_text("Request body", serialized);
    }
    auto* body = g_bytes_new_take(serialized, std::char_traits<char>::length(serialized));
    json_node_free(root);
    soup_message_set_request_body_from_bytes(message, "application/json", body);
    g_bytes_unref(body);

    auto* request = new Request{message, std::move(callback), show_model_response};
    soup_session_send_and_read_async(session_, message, G_PRIORITY_DEFAULT, cancellable,
                                     finished, request);
}
