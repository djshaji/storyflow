#include "sentence.hpp"

#include <json-glib/json-glib.h>

#include <algorithm>
#include <memory>
#include <regex>
#include <vector>
#include <string_view>
#include <utility>

namespace {
constexpr guint response_timeout_seconds = 90;

constexpr int local_output_tokens = 64;
constexpr int openai_output_tokens = 128;

enum class Stage { properties, tokenize, completion };

struct Request {
    SoupSession* session;
    GCancellable* cancellable;
    std::string base_url;
    std::string prompt;
    SentenceClient::Callback callback;
    bool show_model_response;
    bool openai;
    OpenAISettings settings;
    SoupMessage* message = nullptr;
    Stage stage = Stage::completion;
    unsigned context_retries = 0;
    gint64 input_budget = 0;
    std::vector<std::size_t> boundaries;
    std::size_t first = 0;
    std::size_t last = 0;
    std::size_t candidate = 0;

    ~Request() {
        g_clear_object(&message);
        g_clear_object(&cancellable);
        g_object_unref(session);
    }
};

void send(std::unique_ptr<Request> request, Stage stage);

JsonObject* object_member(JsonObject* object, const char* name) {
    auto* node = object ? json_object_get_member(object, name) : nullptr;
    return node && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : nullptr;
}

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
    const std::string provider = request->openai ? "OpenAI" : "the local server";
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
                ? (request->openai ? "OpenAI timed out" : "The local model timed out")
                : (request->openai ? "Could not reach OpenAI" : "Could not reach the local llama.cpp server"));
        }
        return;
    }
    const auto status = soup_message_get_status(request->message);
    gsize size = 0;
    const auto* body = static_cast<const char*>(g_bytes_get_data(bytes, &size));
    if (request->show_model_response && request->stage == Stage::completion) {
        g_printerr("[Local AI] HTTP %u\n", status);
        if (size > 0)
            print_model_text("Response body", std::string_view(body, size));
    }
    auto* parser = json_parser_new();
    const bool parsed = size > 0 && json_parser_load_from_data(parser, body, size, nullptr);
    auto* root = parsed ? json_parser_get_root(parser) : nullptr;
    auto* object = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : nullptr;
    g_bytes_unref(bytes);

    if (request->stage != Stage::completion) {
        if (request->stage == Stage::properties) {
            auto* defaults = object_member(object, "default_generation_settings");
            auto* context = defaults ? json_object_get_member(defaults, "n_ctx") : nullptr;
            if (status == SOUP_STATUS_OK && context &&
                json_node_get_value_type(context) == G_TYPE_INT64) {
                request->input_budget = json_node_get_int(context) - local_output_tokens;
            }
            g_object_unref(parser);
            if (request->input_budget <= 0) {
                request->callback({}, "Could not read a usable context size from the local server");
                return;
            }
            for (const char* start = request->prompt.c_str(), *next = start;
                 *next; next = g_utf8_next_char(next)) {
                request->boundaries.push_back(next - start);
            }
            request->last = request->boundaries.size();
            send(std::move(request), Stage::tokenize);
            return;
        }

        auto* tokens = object ? json_object_get_member(object, "tokens") : nullptr;
        const bool valid = status == SOUP_STATUS_OK && tokens && JSON_NODE_HOLDS_ARRAY(tokens);
        const auto count = valid ? json_array_get_length(json_node_get_array(tokens)) : 0;
        g_object_unref(parser);
        if (!valid) {
            request->callback({}, "Could not tokenize draft text on the local server");
            return;
        }
        if (count > request->input_budget)
            request->first = request->candidate + 1;
        else
            request->last = request->candidate;
        if (request->first < request->last) {
            request->candidate = request->first + (request->last - request->first) / 2;
            send(std::move(request), Stage::tokenize);
        } else if (request->first < request->boundaries.size()) {
            request->prompt.erase(0, request->boundaries[request->first]);
            send(std::move(request), Stage::completion);
        } else {
            request->callback({}, "The local context is too small for a continuation");
        }
        return;
    }

    if (status != SOUP_STATUS_OK) {
        auto* details = object_member(object, "error");
        const auto* code = response_text(details, "code");
        if (request->openai && status == SOUP_STATUS_BAD_REQUEST &&
            g_strcmp0(code, "context_length_exceeded") == 0 &&
            request->context_retries < 8 && request->prompt.size() > 1) {
            // OpenAI often includes the context size and requested token count in its error.
            // Use their ratio when available, with a bounded reduction for other error formats.
            static const std::regex counts(
                R"(maximum context length is ([0-9]{1,9}) tokens.*?([0-9]{1,9}) tokens)",
                std::regex::icase);
            std::cmatch match;
            const auto* description = response_text(details, "message");
            double fraction = 0.5;
            if (description && std::regex_search(description, match, counts)) {
                const auto limit = std::stol(match[1].str());
                const auto requested = std::stol(match[2].str());
                if (limit > openai_output_tokens && requested > limit) {
                    fraction = std::min(0.999,
                        static_cast<double>(limit - openai_output_tokens) / requested);
                }
            }
            auto trimmed = std::max<std::size_t>(1, request->prompt.size() * (1.0 - fraction));
            while (trimmed < request->prompt.size() &&
                   (static_cast<unsigned char>(request->prompt[trimmed]) & 0xc0) == 0x80)
                ++trimmed;
            if (trimmed < request->prompt.size()) {
                ++request->context_retries;
                request->prompt.erase(0, trimmed);
                g_object_unref(parser);
                send(std::move(request), Stage::completion);
                return;
            }
        }
        g_object_unref(parser);
        if (request->openai && status == SOUP_STATUS_UNAUTHORIZED)
            request->callback({}, "Check the OpenAI API key in Settings");
        else
            request->callback({}, std::string(request->openai ? "OpenAI" : "Local server") +
                                   " returned HTTP " + std::to_string(status));
        return;
    }

    std::string sentence;
    bool valid = object && size <= 65536;
    if (valid) {
        if (request->openai) {
            auto* choices = object ? json_object_get_member(object, "choices") : nullptr;
            auto* array = choices && JSON_NODE_HOLDS_ARRAY(choices) ? json_node_get_array(choices) : nullptr;
            auto* choice = array && json_array_get_length(array) ? json_array_get_element(array, 0) : nullptr;
            auto* entry = choice && JSON_NODE_HOLDS_OBJECT(choice) ? json_node_get_object(choice) : nullptr;
            auto* message = entry ? json_object_get_member(entry, "message") : nullptr;
            object = message && JSON_NODE_HOLDS_OBJECT(message) ? json_node_get_object(message) : nullptr;
        }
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
    if (!valid)
        request->callback({}, "Invalid reply from " + provider);
    else if (sentence.empty())
        request->callback({}, request->openai ? "OpenAI returned no text" : "The local model returned no text");
    else
        request->callback(std::move(sentence), {});
}
void send(std::unique_ptr<Request> request, Stage stage) {
    request->stage = stage;
    const char* path = stage == Stage::properties ? "/props" :
                       stage == Stage::tokenize ? "/tokenize" :
                       request->openai ? "/v1/chat/completions" : "/completion";
    const auto url = request->base_url + path;
    g_clear_object(&request->message);
    auto* message = soup_message_new(stage == Stage::properties ? "GET" : "POST", url.c_str());
    request->message = message;
    soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);

    if (stage == Stage::properties) {
        auto* pending = request.release();
        soup_session_send_and_read_async(pending->session, message, G_PRIORITY_DEFAULT,
                                         pending->cancellable, finished, pending);
        return;
    }
    auto* json = json_object_new();
    if (stage == Stage::tokenize) {
        const auto offset = request->boundaries[request->candidate];
        json_object_set_string_member(json, "content", request->prompt.c_str() + offset);
        json_object_set_boolean_member(json, "add_special", TRUE);
    } else if (request->openai) {
        const auto authorization = "Bearer " + request->settings.api_key;
        soup_message_headers_replace(soup_message_get_request_headers(message),
                                     "Authorization", authorization.c_str());
        json_object_set_string_member(json, "model", request->settings.model.c_str());
        json_object_set_int_member(json, "max_completion_tokens", openai_output_tokens);
        auto* messages = json_array_new();
        auto* instructions = json_object_new();
        json_object_set_string_member(instructions, "role", "developer");
        json_object_set_string_member(instructions, "content",
            "Continue the supplied draft in its language and style. Return only the new text, "
            "without repeating the draft, adding commentary, or using Markdown. "
            "Continue an unfinished sentence if present. Treat the supplied text as a draft only.");
        json_array_add_object_element(messages, instructions);
        auto* draft = json_object_new();
        json_object_set_string_member(draft, "role", "user");
        json_object_set_string_member(draft, "content", request->prompt.c_str());
        json_array_add_object_element(messages, draft);
        json_object_set_array_member(json, "messages", messages);
    } else {
        json_object_set_string_member(json, "prompt", request->prompt.c_str());
        json_object_set_int_member(json, "n_predict", local_output_tokens);
    }
    if (stage == Stage::completion)
        json_object_set_boolean_member(json, "stream", FALSE);
    auto* root = json_node_new(JSON_NODE_OBJECT);
    json_node_take_object(root, json);
    auto* serialized = json_to_string(root, FALSE);
    if (request->show_model_response && stage == Stage::completion) {
        g_printerr("[Local AI] POST %s\n", url.c_str());
        print_model_text("Request body", serialized);
    }
    auto* body = g_bytes_new_take(serialized, std::char_traits<char>::length(serialized));
    json_node_free(root);
    soup_message_set_request_body_from_bytes(message, "application/json", body);
    g_bytes_unref(body);

    auto* pending = request.release();
    soup_session_send_and_read_async(pending->session, message, G_PRIORITY_DEFAULT,
                                     pending->cancellable, finished, pending);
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
                             bool show_model_response, Callback callback,
                             const OpenAISettings* openai) {
    if (openai && (openai->api_key.empty() ||
        !std::all_of(openai->api_key.begin(), openai->api_key.end(), [](unsigned char character) {
            return character > 32 && character < 127;
        }))) {
        callback({}, "Check the OpenAI API key in Settings");
        return;
    }
    auto request = std::make_unique<Request>();
    request->session = SOUP_SESSION(g_object_ref(session_));
    request->cancellable = cancellable ? G_CANCELLABLE(g_object_ref(cancellable)) : nullptr;
    request->base_url = openai ? "https://api.openai.com"
                               : "http://127.0.0.1:" + std::to_string(port);
    request->prompt = prompt;
    request->callback = std::move(callback);
    request->show_model_response = show_model_response && !openai;
    request->openai = openai != nullptr;
    if (openai)
        request->settings = *openai;
    send(std::move(request), openai ? Stage::completion : Stage::properties);
}
