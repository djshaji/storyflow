#pragma once

#include <gio/gio.h>
#include <libsoup/soup.h>

#include <functional>
#include <string>

struct OpenAISettings {
    std::string model = "gpt-4.1-mini";
    std::string api_key;
};

class SentenceClient {
public:
    using Callback = std::function<void(std::string, std::string)>;

    SentenceClient();
    ~SentenceClient();
    SentenceClient(const SentenceClient&) = delete;
    SentenceClient& operator=(const SentenceClient&) = delete;

    void request(unsigned port, const std::string& prompt, GCancellable* cancellable,
                 bool show_model_response, Callback callback,
                 const OpenAISettings* openai = nullptr);

private:
    SoupSession* session_;
};
