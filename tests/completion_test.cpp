#define STORYFLOW_EDITOR_TEST
#include "../src/main.cpp"

#include <json-glib/json-glib.h>

namespace {
bool press(Editor& editor, guint key, guint modifiers = 0) {
    GdkEventKey event{};
    event.type = GDK_KEY_PRESS;
    event.keyval = key;
    event.state = modifiers;
    gboolean handled = FALSE;
    g_signal_emit_by_name(editor.view, "key-press-event", &event, &handled);
    return handled;
}

void type(Editor& editor, const char* text) {
    gtk_text_buffer_begin_user_action(editor.buffer);
    gtk_text_buffer_insert_at_cursor(editor.buffer, text, -1);
    gtk_text_buffer_end_user_action(editor.buffer);
}

std::string html(Editor& editor) {
    return to_html(read_buffer(editor.buffer));
}

bool wait_for(const std::function<bool()>& done) {
    const auto deadline = g_get_monotonic_time() + G_TIME_SPAN_SECOND * 3;
    while (!done() && g_get_monotonic_time() < deadline) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        g_usleep(1000);
    }
    return done();
}

struct MockServer {
    const char* response = R"({"content":" dim. The second sentence."})";
    int replies = 0;
    bool received_prompt = false;
    bool small_context = false;
};

void handle_sentence(SoupServer*, SoupServerMessage* message, const char* path,
                     GHashTable*, gpointer data) {
    auto* mock = static_cast<MockServer*>(data);
    if (g_str_equal(path, "/props")) {
        const std::string response = mock->small_context
            ? R"({"default_generation_settings":{"n_ctx":89}})"
            : R"({"default_generation_settings":{"n_ctx":4096}})";
        soup_server_message_set_status(message, SOUP_STATUS_OK, nullptr);
        soup_server_message_set_response(message, "application/json", SOUP_MEMORY_COPY,
                                         response.data(), response.size());
        return;
    }
    auto* bytes = soup_message_body_flatten(soup_server_message_get_request_body(message));
    gsize length = 0;
    const auto* raw = static_cast<const char*>(g_bytes_get_data(bytes, &length));
    const std::string_view request(raw, length);
    if (g_str_equal(path, "/tokenize")) {
        auto* parser = json_parser_new();
        json_parser_load_from_data(parser, raw, length, nullptr);
        auto* object = json_node_get_object(json_parser_get_root(parser));
        const auto count = g_utf8_strlen(json_object_get_string_member(object, "content"), -1);
        std::string response = R"({"tokens":[)";
        for (glong i = 0; i < count; ++i)
            response += i == 0 ? "1" : ",1";
        response += "]}";
        g_object_unref(parser);
        g_bytes_unref(bytes);
        soup_server_message_set_status(message, SOUP_STATUS_OK, nullptr);
        soup_server_message_set_response(message, "application/json", SOUP_MEMORY_COPY,
                                         response.data(), response.size());
        return;
    }
    mock->received_prompt = request.find(mock->small_context
        ? R"("prompt":"Mara paused. The lamp was")"
        : "Earlier context. Mara paused. The lamp was") != request.npos &&
        request.find("\"stop\"") == request.npos;
    g_bytes_unref(bytes);
    soup_server_message_set_status(message, SOUP_STATUS_OK, nullptr);
    soup_server_message_set_response(message, "application/json", SOUP_MEMORY_COPY,
                                     mock->response, std::char_traits<char>::length(mock->response));
    soup_server_message_pause(message);
    using Reply = std::pair<MockServer*, SoupServerMessage*>;
    g_timeout_add_full(G_PRIORITY_DEFAULT, 50, +[](gpointer payload) -> gboolean {
        auto* reply = static_cast<Reply*>(payload);
        ++reply->first->replies;
        soup_server_message_unpause(reply->second);
        return G_SOURCE_REMOVE;
    }, new Reply{mock, SOUP_SERVER_MESSAGE(g_object_ref(message))}, +[](gpointer payload) {
        auto* reply = static_cast<Reply*>(payload);
        g_object_unref(reply->second);
        delete reply;
    });
}

bool check_sentences(Editor& editor) {
    MockServer mock;
    auto* server = soup_server_new(nullptr, nullptr);
    auto* address = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    auto* socket = g_inet_socket_address_new(address, 0);
    g_object_unref(address);
    const bool listening = soup_server_listen(server, socket, static_cast<SoupServerListenOptions>(0),
                                             nullptr);
    g_object_unref(socket);
    if (!listening) {
        g_object_unref(server);
        return false;
    }
    auto* uris = soup_server_get_uris(server);
    editor.sentence_port = g_uri_get_port(static_cast<GUri*>(uris->data));
    g_slist_free_full(uris, +[](gpointer uri) { g_uri_unref(static_cast<GUri*>(uri)); });
    soup_server_add_handler(server, nullptr, handle_sentence, &mock, nullptr);
    auto end = editor.cursor();
    gtk_text_buffer_get_end_iter(editor.buffer, &end);
    gtk_text_buffer_place_cursor(editor.buffer, &end);
    type(editor, "\n\nEarlier context. Mara paused. The lamp was");
    const auto before = html(editor);
    const auto status_is = [&](std::string_view text) {
        return gtk_label_get_text(editor.sentence_status) == text;
    };
    bool passed = status_is("Local AI · Idle") &&
                  press(editor, GDK_KEY_space, GDK_CONTROL_MASK) &&
                  status_is("Local AI · Generating…") &&
                  wait_for([&] { return !editor.sentence_request; }) &&
                  status_is("Local AI · Suggestion ready") &&
                  mock.received_prompt && editor.suggestion == " dim. The second sentence." && html(editor) == before &&
                  press(editor, GDK_KEY_Tab) && html(editor).find("The lamp was dim. The second sentence.") != std::string::npos &&
                  press(editor, GDK_KEY_z, GDK_CONTROL_MASK) && html(editor) == before;

    mock.small_context = true;
    mock.received_prompt = false;
    passed = passed && press(editor, GDK_KEY_space, GDK_CONTROL_MASK) &&
             wait_for([&] { return !editor.sentence_request; }) && mock.received_prompt;
    mock.small_context = false;

    for (int attempt = 0; passed && attempt < 3; ++attempt) {
        const auto previous_replies = mock.replies;
        mock.received_prompt = false;
        passed = press(editor, GDK_KEY_space, GDK_CONTROL_MASK) &&
                 wait_for([&] { return mock.received_prompt; });
        if (!passed)
            break;
        if (attempt == 0) {
            auto caret = editor.cursor();
            gtk_text_iter_backward_char(&caret);
            gtk_text_buffer_place_cursor(editor.buffer, &caret);
        } else if (attempt == 1) {
            type(editor, "x");
        } else {
            passed = press(editor, GDK_KEY_Escape);
        }
        passed = wait_for([&] { return mock.replies > previous_replies; }) &&
                 passed && !editor.sentence_request && editor.suggestion != " dim. The second sentence." &&
                 status_is("Local AI · Idle");
        gtk_text_buffer_get_end_iter(editor.buffer, &end);
        gtk_text_buffer_place_cursor(editor.buffer, &end);
    }

    mock.response = R"({"content":"\n dim in the fog  \nA second line"})";
    passed = passed && press(editor, GDK_KEY_space, GDK_CONTROL_MASK) &&
             wait_for([&] { return !editor.sentence_request; }) &&
             editor.suggestion == " dim in the fog  \nA second line" && status_is("Local AI · Suggestion ready") &&
             press(editor, GDK_KEY_Tab) && html(editor).find("dim in the fog  <br>A second line") != std::string::npos;
    mock.response = R"({"content":" \n\t "})";
    passed = passed && press(editor, GDK_KEY_space, GDK_CONTROL_MASK) &&
             wait_for([&] { return !editor.sentence_request; }) &&
             editor.suggestion.empty() && status_is("Local AI · The local model returned no text");

    auto* settings = g_key_file_new();
    g_key_file_set_boolean(settings, "SentenceCompletion", "Automatic", TRUE);
    editor.load_sentence_settings(settings);
    g_key_file_unref(settings);
    mock.response = R"({"content":" and went quiet."})";
    if (passed) {
        type(editor, " ");
        passed = editor.sentence_timer && !editor.sentence_request &&
                 wait_for([&] { return editor.sentence_suggestion; }) &&
                 !editor.sentence_timer && !editor.sentence_request &&
                 editor.suggestion == "and went quiet.";
    }
    if (passed) {
        type(editor, "M");
        passed = !editor.sentence_suggestion && editor.sentence_timer &&
                 wait_for([&] { return editor.sentence_request; });
    }
    if (passed) {
        type(editor, "a");
        passed = !editor.sentence_suggestion && !editor.sentence_request &&
                 editor.sentence_timer && press(editor, GDK_KEY_Escape) &&
                 !editor.sentence_timer;
    }
    editor.automatic_sentence = false;

    editor.cancel_sentence();
    soup_server_disconnect(server);
    g_object_unref(server);
    return passed;
}

bool check_openai_settings(Editor& editor) {
    auto* settings = g_key_file_new();
    g_key_file_set_string(settings, "SentenceCompletion", "Provider", "OpenAI");
    g_key_file_set_string(settings, "SentenceCompletion", "Model", "custom-model");
    editor.load_sentence_settings(settings);
    const bool passed = editor.use_openai && editor.openai.model == "custom-model" &&
                        editor.openai.api_key.empty() &&
                        press(editor, GDK_KEY_space, GDK_CONTROL_MASK) &&
                        !editor.sentence_request && editor.suggestion.empty() &&
                        std::string_view(gtk_label_get_text(editor.sentence_status)) ==
                            "OpenAI · Add an API key in Settings";
    g_key_file_set_string(settings, "SentenceCompletion", "Provider", "Local");
    editor.load_sentence_settings(settings);
    editor.cancel_sentence();
    g_key_file_unref(settings);
    return passed && !editor.use_openai;
}

bool check_capitalization(Editor& editor) {
    type(editor, "\nEnd.  ");
    const auto before = html(editor);
    type(editor, "é");
    if (html(editor).find("End.  É") == std::string::npos ||
        !press(editor, GDK_KEY_z, GDK_CONTROL_MASK) || html(editor) != before ||
        !press(editor, GDK_KEY_y, GDK_CONTROL_MASK) ||
        html(editor).find("End.  É") == std::string::npos)
        return false;

    type(editor, "\n3.");
    type(editor, "x");
    type(editor, " End. lowercase block");
    return html(editor).find("3.x End. lowercase block") != std::string::npos;
}

bool check_editor(Editor& editor) {
    type(editor, "whis");
    const auto before = html(editor);
    if (editor.suggestion != "pered" || before.find("whispered") != std::string::npos ||
        !press(editor, GDK_KEY_Escape) || !editor.suggestion.empty() || html(editor) != before)
        return false;

    type(editor, "p");
    if (editor.suggestion != "ered" || !press(editor, GDK_KEY_Tab) ||
        html(editor).find("whispered") == std::string::npos ||
        !press(editor, GDK_KEY_z, GDK_CONTROL_MASK) ||
        html(editor).find("whisp</pre>") == std::string::npos)
        return false;

    type(editor, "\nMirehaven. Mirehaven.\n went home.");
    GtkTextIter position;
    gtk_text_buffer_get_iter_at_line(editor.buffer, &position, 2);
    gtk_text_buffer_place_cursor(editor.buffer, &position);
    type(editor, "Mir");
    if (editor.suggestion != "ehaven" || !press(editor, GDK_KEY_Right, GDK_MOD1_MASK) ||
        html(editor).find("Mirehaven went home.") == std::string::npos)
        return false;

    type(editor, "\nMir");
    if (editor.suggestion.empty())
        return false;
    position = editor.cursor();
    gtk_text_iter_backward_char(&position);
    gtk_text_buffer_place_cursor(editor.buffer, &position);
    if (!editor.suggestion.empty())
        return false;

    gtk_text_buffer_get_end_iter(editor.buffer, &position);
    gtk_text_buffer_place_cursor(editor.buffer, &position);
    type(editor, "\nMir");
    if (editor.suggestion.empty())
        return false;
    auto anchor = editor.cursor();
    position = anchor;
    gtk_text_iter_backward_char(&anchor);
    gtk_text_buffer_select_range(editor.buffer, &position, &anchor);
    if (!editor.suggestion.empty())
        return false;

    gtk_text_buffer_get_end_iter(editor.buffer, &position);
    gtk_text_buffer_place_cursor(editor.buffer, &position);
    type(editor, "\nhe shook ");
    const auto phrase_before = html(editor);
    if (editor.suggestion != "his head" ||
        !press(editor, GDK_KEY_Right, GDK_MOD1_MASK) ||
        editor.suggestion != " head" ||
        html(editor).find("he shook his</pre>") == std::string::npos ||
        !press(editor, GDK_KEY_Tab) ||
        html(editor).find("he shook his head</pre>") == std::string::npos ||
        !press(editor, GDK_KEY_z, GDK_CONTROL_MASK) ||
        html(editor).find("he shook his</pre>") == std::string::npos ||
        !press(editor, GDK_KEY_z, GDK_CONTROL_MASK) || html(editor) != phrase_before)
        return false;

    type(editor, " ");
    if (editor.suggestion != "his head" || !press(editor, GDK_KEY_Tab) ||
        html(editor).find("he shook  his head</pre>") == std::string::npos ||
        !press(editor, GDK_KEY_z, GDK_CONTROL_MASK))
        return false;

    type(editor, ".");
    type(editor, " ");
    return editor.suggestion.empty();
}
}

int main(int argc, char** argv) {
    g_unsetenv("OPENAI_API_KEY");
    gtk_init(&argc, &argv);
    const WordCompleter predictor{"whisper 3\nwhispered 12\nwhistle 8\n"};
    if (!predictor.suffix("wh", "", "").empty() ||
        predictor.suffix("Whis", "", "") != "pered" ||
        predictor.suffix("WHIS", "", "") != "PERED" ||
        predictor.suffix("whis", "whistle whistle", "whispered") != "tle" ||
        predictor.suffix("Élo", "Élodie Élodie", "") != "die" ||
        predictor.suffix("Mir", "", "Mirehaven") != "ehaven") {
        g_printerr("Word ranking or case handling failed\n");
        return 1;
    }

    const PhraseCompleter phrases{"look\there\nwe look\taway\nlook away\tfrom\naway from\thome\nfrom home\tagain\n"};
    if (phrases.continuation("We", "look") != "away from home" ||
        phrases.continuation("they", "look") != "here" ||
        !phrases.continuation("we", "unknown").empty()) {
        g_printerr("Phrase backoff or length limit failed\n");
        return 1;
    }

    auto* app = gtk_application_new(nullptr, G_APPLICATION_NON_UNIQUE);
    if (!g_application_register(G_APPLICATION(app), nullptr, nullptr)) {
        g_object_unref(app);
        return 1;
    }
    activate(app, nullptr);
    auto* window = GTK_WINDOW(gtk_application_get_windows(app)->data);
    auto* editor = static_cast<Editor*>(g_object_get_data(G_OBJECT(window), "editor"));
    const bool passed = check_editor(*editor) && check_sentences(*editor) &&
                        check_openai_settings(*editor) && check_capitalization(*editor);
    if (!passed)
        g_printerr("Editor completion interaction failed\n");
    gtk_widget_destroy(GTK_WIDGET(window));
    g_object_unref(app);
    return passed ? 0 : 1;
}
