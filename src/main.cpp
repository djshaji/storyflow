#include "completion.hpp"
#include "document.hpp"
#include "sentence.hpp"
#include "profiles.hpp"
#include "word_data.hpp"

#include <gdk/gdkkeysyms.h>
#include <gio/gio.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr guint sentence_idle_delay_ms = 1200;

bool continues_word(gunichar character) {
    return g_unichar_isalpha(character) || g_unichar_ismark(character);
}

constexpr std::array<const char*, 4> writing_profiles{
    "Fiction", "Literary fiction", "Academic", "Personal"
};

std::string journal_path() {
    gchar* directory = g_build_filename(g_get_user_data_dir(), "storyflow", nullptr);
    g_mkdir_with_parents(directory, 0700);
    gchar* filename = g_build_filename(directory, "profiles.sqlite3", nullptr);
    std::string path(filename);
    g_free(filename);
    g_free(directory);
    return path;
}

std::string settings_path() {
    auto* filename = g_build_filename(g_get_user_config_dir(), "storyflow", "settings.ini", nullptr);
    std::string path(filename);
    g_free(filename);
    return path;
}

struct Snapshot {
    Document document;
    int anchor;
    int cursor;
    std::uint64_t revision;
};

struct Editor {
    GtkWidget* window = nullptr;
    GtkWidget* view = nullptr;
    GtkCssProvider* editor_css = gtk_css_provider_new();
    GtkHeaderBar* header = nullptr;
    GtkLabel* sentence_status = nullptr;
    GtkTextBuffer* buffer = nullptr;
    GtkWidget* bold_button = nullptr;
    GtkWidget* italic_button = nullptr;
    ProfileStore profiles{journal_path()};
    std::string active_profile;
    Vocabulary profile_words;
    Transitions profile_phrases;
    std::string filename;
    Snapshot pending_snapshot;
    std::vector<Snapshot> undo_stack;
    std::vector<Snapshot> redo_stack;
    WordCompleter predictor{word_frequencies};
    PhraseCompleter phrases{phrase_transitions};
    std::string suggestion;
    bool sentence_suggestion = false;
    SentenceClient sentence_client;
    bool use_openai = false;
    OpenAISettings openai;
    bool show_model_response = false;
    bool automatic_sentence = false;
    bool edited_text = false;
    guint sentence_timer = 0;
    GCancellable* sentence_request = nullptr;
    std::shared_ptr<int> lifetime = std::make_shared<int>(0);
    std::uint64_t sentence_generation = 0;
    guint sentence_key = GDK_KEY_space;
    GdkModifierType sentence_modifiers = GDK_CONTROL_MASK;
    unsigned sentence_port = 8080;
    std::uint64_t revision = 0;
    std::uint64_t saved_revision = 0;
    std::uint64_t next_revision = 0;
    bool restoring = false;
    bool accepting_suggestion = false;
    bool in_action = false;
    bool updating_buttons = false;
    bool pending_format = false;
    bool pending_bold = false;
    bool pending_italic = false;
    int pending_offset = 0;

    Editor() {
        if (const char* shortcut = g_getenv("STORYFLOW_SENTENCE_SHORTCUT")) {
            guint key = 0;
            GdkModifierType modifiers{};
            gtk_accelerator_parse(shortcut, &key, &modifiers);
            if (key && (modifiers & (GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK)) &&
                gtk_accelerator_valid(key, modifiers)) {
                sentence_key = key;
                sentence_modifiers = modifiers;
            }
        }
        if (const char* value = g_getenv("STORYFLOW_LLAMA_PORT")) {
            guint64 port = 0;
            if (g_ascii_string_to_unsigned(value, 10, 1, 65535, &port, nullptr))
                sentence_port = static_cast<unsigned>(port);
        }
    }

    ~Editor() {
        g_object_unref(editor_css);
        lifetime.reset();
        g_clear_handle_id(&sentence_timer, g_source_remove);
        if (sentence_request)
            g_cancellable_cancel(sentence_request);
        g_clear_object(&sentence_request);
    }

    void set_sentence_status(const char* status) {
        const auto text = std::string(use_openai ? "OpenAI · " : "Local AI · ") + status;
        gtk_label_set_text(sentence_status, text.c_str());
    }

    void cancel_sentence() {
        g_clear_handle_id(&sentence_timer, g_source_remove);
        ++sentence_generation;
        if (sentence_request)
            g_cancellable_cancel(sentence_request);
        g_clear_object(&sentence_request);
        set_sentence_status("Idle");
        if (sentence_suggestion)
            set_suggestion({});
    }

    void schedule_sentence() {
        const auto position = cursor();
        if (!automatic_sentence || gtk_text_buffer_get_has_selection(buffer) ||
            !gtk_text_iter_ends_line(&position))
            return;
        sentence_timer = g_timeout_add(sentence_idle_delay_ms, +[](gpointer data) -> gboolean {
            auto* editor = static_cast<Editor*>(data);
            editor->sentence_timer = 0;
            editor->request_sentence(true);
            return G_SOURCE_REMOVE;
        }, this);
    }

    void request_sentence(bool automatic = false) {
        cancel_sentence();
        if (!automatic)
            set_suggestion({});
        auto end = cursor();
        if (gtk_text_buffer_get_has_selection(buffer) || !gtk_text_iter_ends_line(&end)) {
            set_sentence_status("Place the caret at the end of a line");
            return;
        }
        GtkTextIter start;
        gtk_text_buffer_get_start_iter(buffer, &start);
        gchar* raw = gtk_text_buffer_get_text(buffer, &start, &end, TRUE);
        std::string prompt(raw);
        g_free(raw);
        if (prompt.find_last_not_of(" \t\r\n") == std::string::npos) {
            set_sentence_status("Write some text first");
            return;
        }
        auto previous = end;
        const bool after_space = gtk_text_iter_backward_char(&previous) &&
                                 g_unichar_isspace(gtk_text_iter_get_char(&previous));
        const char* env_key = g_getenv("OPENAI_API_KEY");
        auto settings = openai;
        if (settings.api_key.empty() && env_key)
            settings.api_key = env_key;
        if (use_openai && settings.api_key.empty()) {
            set_sentence_status("Add an API key in Settings");
            return;
        }
        sentence_request = g_cancellable_new();
        const auto generation = sentence_generation;
        set_sentence_status("Generating…");
        sentence_client.request(sentence_port, prompt, sentence_request, show_model_response,
            [this, alive = std::weak_ptr<int>(lifetime), generation, after_space, automatic]
            (std::string sentence, const std::string& error) {
                if (alive.expired() || generation != sentence_generation)
                    return;
                g_clear_object(&sentence_request);
                if (after_space && !sentence.empty())
                    sentence.erase(0, sentence.find_first_not_of(" \t"));
                if (use_openai && !after_space && !sentence.empty() &&
                    g_unichar_isalnum(g_utf8_get_char(sentence.c_str())))
                    sentence.insert(0, 1, ' ');
                set_sentence_status(error.empty() ? "Suggestion ready" : error.c_str());
                if (error.empty() || !automatic)
                    set_suggestion(std::move(sentence), error.empty());
            }, use_openai ? &settings : nullptr);
    }

    void load_profile() {
        if (active_profile.empty()) {
            profile_words.clear();
            profile_phrases.clear();
        } else if (!profiles.load(active_profile, profile_words, profile_phrases)) {
            gtk_header_bar_set_subtitle(header, "Could not load writing profile");
        }
    }

    void change_profile(const char* profile) {
        cancel_sentence();
        set_suggestion({});
        active_profile = profile ? profile : "";
        load_profile();
        if (!profiles.select(active_profile))
            gtk_header_bar_set_subtitle(header, "Could not save profile selection");
        gtk_widget_grab_focus(view);
    }

    void learn_saved_document(const std::string& path, const Document& document) {
        if (active_profile.empty())
            return;
        std::string text;
        for (const auto& run : document)
            text += run.text;
        if (profiles.learn(active_profile, path, writing_statistics(text)))
            load_profile();
        else
            gtk_header_bar_set_subtitle(header, "Story saved, but profile learning failed");
    }

    void update_title() {
        gchar* basename = filename.empty() ? nullptr : g_filename_display_basename(filename.c_str());
        const std::string title = std::string(basename ? basename : "Untitled") +
                                  (revision != saved_revision ? " *" : "") + " — StoryFlow";
        gtk_window_set_title(GTK_WINDOW(window), title.c_str());
        g_free(basename);
    }

    GtkTextIter cursor() const {
        GtkTextIter position;
        gtk_text_buffer_get_iter_at_mark(buffer, &position, gtk_text_buffer_get_insert(buffer));
        return position;
    }

    Snapshot snapshot() const {
        GtkTextIter anchor;
        gtk_text_buffer_get_iter_at_mark(buffer, &anchor, gtk_text_buffer_get_selection_bound(buffer));
        const auto position = cursor();
        return {read_buffer(buffer), gtk_text_iter_get_offset(&anchor),
                gtk_text_iter_get_offset(&position), revision};
    }

    bool has_style(const GtkTextIter& position, const char* name) const {
        auto* tag = gtk_text_tag_table_lookup(gtk_text_buffer_get_tag_table(buffer), name);
        return gtk_text_iter_has_tag(&position, tag);
    }

    void sync_buttons() {
        GtkTextIter position = cursor();
        GtkTextIter end;
        const bool selection = gtk_text_buffer_get_selection_bounds(buffer, &position, &end);
        if (!selection)
            gtk_text_iter_backward_char(&position);
        updating_buttons = true;
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(bold_button),
            pending_format ? pending_bold : has_style(position, "bold"));
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(italic_button),
            pending_format ? pending_italic : has_style(position, "italic"));
        updating_buttons = false;
    }

    void set_suggestion(std::string value, bool from_sentence = false) {
        suggestion = std::move(value);
        sentence_suggestion = from_sentence && !suggestion.empty();
        gtk_widget_queue_draw(view);
    }

    static GtkTextIter word_start(GtkTextIter end) {
        GtkTextIter previous = end;
        while (gtk_text_iter_backward_char(&previous) &&
               continues_word(gtk_text_iter_get_char(&previous)))
            end = previous;
        return end;
    }

    std::string phrase_at(GtkTextIter end) const {
        auto read_previous = [this](GtkTextIter& position) {
            const auto boundary = position;
            GtkTextIter previous = position;
            while (gtk_text_iter_backward_char(&previous) &&
                   gtk_text_iter_get_char(&previous) == ' ')
                position = previous;
            if (gtk_text_iter_equal(&position, &boundary) ||
                !gtk_text_iter_backward_char(&position) ||
                !continues_word(gtk_text_iter_get_char(&position)))
                return std::string{};
            gtk_text_iter_forward_char(&position);
            const auto start = word_start(position);
            gchar* text = gtk_text_buffer_get_text(buffer, &start, &position, TRUE);
            std::string word(text);
            g_free(text);
            position = start;
            return word;
        };
        auto recent = read_previous(end);
        if (recent.empty())
            return {};
        auto older = read_previous(end);
        return phrases.continuation(std::move(older), std::move(recent), profile_phrases);
    }

    void predict() {
        const GtkTextIter end = cursor();
        if (gtk_text_buffer_get_has_selection(buffer) ||
            continues_word(gtk_text_iter_get_char(&end))) {
            set_suggestion({});
            return;
        }

        auto previous = end;
        if (gtk_text_iter_backward_char(&previous) && gtk_text_iter_get_char(&previous) == ' ') {
            set_suggestion(phrase_at(end));
            return;
        }

        const auto start = word_start(end);
        if (gtk_text_iter_get_offset(&end) - gtk_text_iter_get_offset(&start) < 3) {
            set_suggestion({});
            return;
        }

        GtkTextIter document_start, document_end;
        gtk_text_buffer_get_bounds(buffer, &document_start, &document_end);
        gchar* prefix = gtk_text_buffer_get_text(buffer, &start, &end, TRUE);
        gchar* before = gtk_text_buffer_get_text(buffer, &document_start, &start, TRUE);
        gchar* after = gtk_text_buffer_get_text(buffer, &end, &document_end, TRUE);
        set_suggestion(predictor.suffix(prefix, before, after, profile_words));
        g_free(prefix);
        g_free(before);
        g_free(after);
    }

    void remember(std::vector<Snapshot>& stack, Snapshot state) {
        if (stack.size() == 64)
            stack.erase(stack.begin());
        stack.push_back(std::move(state));
    }

    void begin_action() {
        if (!restoring) {
            cancel_sentence();
            in_action = true;
            edited_text = false;
            pending_snapshot = snapshot();
        }
    }

    void end_action() {
        if (restoring)
            return;
        in_action = false;
        const auto position = cursor();
        pending_offset = gtk_text_iter_get_offset(&position);
        remember(undo_stack, std::move(pending_snapshot));
        redo_stack.clear();
        revision = ++next_revision;
        update_title();
        sync_buttons();
        predict();
        if (edited_text)
            schedule_sentence();
    }

    void restore(std::vector<Snapshot>& from, std::vector<Snapshot>& to) {
        cancel_sentence();
        if (from.empty())
            return;
        remember(to, snapshot());
        Snapshot state = std::move(from.back());
        from.pop_back();
        restoring = true;
        pending_format = false;
        write_buffer(buffer, state.document);
        GtkTextIter anchor, position;
        gtk_text_buffer_get_iter_at_offset(buffer, &anchor, state.anchor);
        gtk_text_buffer_get_iter_at_offset(buffer, &position, state.cursor);
        gtk_text_buffer_select_range(buffer, &position, &anchor);
        restoring = false;
        revision = state.revision;
        set_suggestion({});
        sync_buttons();
        update_title();
    }

    void toggle_style(const char* name) {
        if (updating_buttons)
            return;
        GtkTextIter start, end;
        if (!gtk_text_buffer_get_selection_bounds(buffer, &start, &end)) {
            if (!pending_format) {
                const auto position = cursor();
                pending_offset = gtk_text_iter_get_offset(&position);
                pending_format = true;
            }
            pending_bold = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(bold_button));
            pending_italic = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(italic_button));
        } else {
            GtkTextIter scan = start;
            while (gtk_text_iter_compare(&scan, &end) < 0 && has_style(scan, name))
                gtk_text_iter_forward_char(&scan);
            gtk_text_buffer_begin_user_action(buffer);
            if (gtk_text_iter_equal(&scan, &end))
                gtk_text_buffer_remove_tag_by_name(buffer, name, &start, &end);
            else
                gtk_text_buffer_apply_tag_by_name(buffer, name, &start, &end);
            gtk_text_buffer_end_user_action(buffer);
        }
        gtk_widget_grab_focus(view);
    }

    void capitalize_after_period(GtkTextIter* position, const gchar* text, gint bytes) {
        if (restoring || !in_action || accepting_suggestion || bytes <= 0 || bytes > 4 ||
            g_utf8_strlen(text, bytes) != 1)
            return;

        const gunichar letter = g_utf8_get_char(text);
        if (!g_unichar_islower(letter))
            return;

        auto previous = *position;
        if (!gtk_text_iter_backward_char(&previous) ||
            !g_unichar_isspace(gtk_text_iter_get_char(&previous)))
            return;
        do {
            if (!gtk_text_iter_backward_char(&previous))
                return;
        } while (g_unichar_isspace(gtk_text_iter_get_char(&previous)));
        if (gtk_text_iter_get_char(&previous) != '.')
            return;

        const gunichar uppercase = g_unichar_toupper(letter);
        if (uppercase == letter)
            return;
        gchar capitalized[6];
        const int length = g_unichar_to_utf8(uppercase, capitalized);
        g_signal_stop_emission_by_name(buffer, "insert-text");
        gtk_text_buffer_insert(buffer, position, capitalized, length);
    }

    void style_insert(GtkTextIter* end, const gchar* text, gint bytes) {
        if (restoring || !pending_format)
            return;
        const int offset = gtk_text_iter_get_offset(end);
        GtkTextIter start;
        gtk_text_buffer_get_iter_at_offset(buffer, &start, offset - g_utf8_strlen(text, bytes));
        for (const auto& style : {std::pair{"bold", pending_bold}, std::pair{"italic", pending_italic}}) {
            if (style.second)
                gtk_text_buffer_apply_tag_by_name(buffer, style.first, &start, end);
            else
                gtk_text_buffer_remove_tag_by_name(buffer, style.first, &start, end);
        }
        pending_offset = offset;
    }

    void accept(bool word_only) {
        const bool from_sentence = sentence_suggestion;
        auto accepted = suggestion;
        std::string remainder;
        if (word_only) {
            const auto boundary = accepted.find_first_of(" \t\r\n", accepted.find_first_not_of(" \t\r\n"));
            if (boundary != std::string::npos) {
                remainder = accepted.substr(boundary);
                accepted.erase(boundary);
            }
        }
        const auto position = cursor();
        GtkTextIter previous = position;
        gtk_text_iter_backward_char(&previous);
        const bool bold = has_style(previous, "bold");
        const bool italic = has_style(previous, "italic");
        const int offset = gtk_text_iter_get_offset(&position);

        gtk_text_buffer_begin_user_action(buffer);
        GtkTextIter end = position;
        accepting_suggestion = true;
        gtk_text_buffer_insert(buffer, &end, accepted.c_str(), -1);
        accepting_suggestion = false;
        GtkTextIter start;
        gtk_text_buffer_get_iter_at_offset(buffer, &start, offset);
        gtk_text_buffer_remove_tag_by_name(buffer, "bold", &start, &end);
        gtk_text_buffer_remove_tag_by_name(buffer, "italic", &start, &end);
        if (bold)
            gtk_text_buffer_apply_tag_by_name(buffer, "bold", &start, &end);
        if (italic)
            gtk_text_buffer_apply_tag_by_name(buffer, "italic", &start, &end);
        gtk_text_buffer_end_user_action(buffer);
        set_suggestion(std::move(remainder), from_sentence);
        if (sentence_suggestion)
            set_sentence_status("Suggestion ready");
    }

    void show_error(const char* heading, const char* detail) {
        auto* dialog = gtk_message_dialog_new(GTK_WINDOW(window), GTK_DIALOG_MODAL,
            GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s", heading);
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", detail);
        gtk_dialog_run(GTK_DIALOG(dialog));
        gtk_widget_destroy(dialog);
    }

    void apply_appearance(GKeyFile* settings) {
        std::string css = "textview {";
        auto* value = g_key_file_get_string(settings, "Editor", "Font", nullptr);
        if (value && g_utf8_validate(value, -1, nullptr)) {
            auto* font = pango_font_description_from_string(value);
            const char* family = pango_font_description_get_family(font);
            const int size = pango_font_description_get_size(font);
            if (family && *family && size > 0) {
                css += "font-family: \"";
                for (const char* character = family; *character; ++character) {
                    if (*character == '"' || *character == '\\')
                        css += '\\';
                    css += g_ascii_iscntrl(*character) ? ' ' : *character;
                }
                char number[G_ASCII_DTOSTR_BUF_SIZE];
                g_ascii_dtostr(number, sizeof(number), static_cast<double>(size) / PANGO_SCALE);
                css += std::string("\"; font-size: ") + number +
                       (pango_font_description_get_size_is_absolute(font) ? "px;" : "pt;");
            }
            pango_font_description_free(font);
        }
        g_free(value);
        std::string text_css;

        for (const auto& [key, property] : std::array<std::pair<const char*, const char*>, 2>{{
                 {"TextColor", "color"}, {"BackgroundColor", "background-color"}}}) {
            auto* color = g_key_file_get_string(settings, "Editor", key, nullptr);
            GdkRGBA rgba;
            if (color && gdk_rgba_parse(&rgba, color)) {
                auto* canonical = gdk_rgba_to_string(&rgba);
                const auto declaration = std::string(property) + ": " + canonical + ";";
                text_css += declaration;
                if (std::string_view(key) == "TextColor")
                    css += declaration;
                g_free(canonical);
            }
            g_free(color);
        }

        css += "} textview text {" + text_css;
        auto* image = g_key_file_get_string(settings, "Editor", "BackgroundImage", nullptr);
        if (image && gdk_pixbuf_get_file_info(image, nullptr, nullptr)) {
            auto* uri = g_filename_to_uri(image, nullptr, nullptr);
            if (uri) {
                css += std::string("background-image: url(\"") + uri +
                       "\"); background-position: center; background-repeat: no-repeat;"
                       "background-size: cover;";
                g_free(uri);
            }
        }
        g_free(image);
        css += "}";
        gtk_css_provider_load_from_data(editor_css, css.c_str(), -1, nullptr);
    }

    void load_sentence_settings(GKeyFile* settings) {
        automatic_sentence = g_key_file_get_boolean(settings, "SentenceCompletion", "Automatic", nullptr);
        auto* provider = g_key_file_get_string(settings, "SentenceCompletion", "Provider", nullptr);
        use_openai = g_strcmp0(provider, "OpenAI") == 0;
        g_free(provider);
        auto* model = g_key_file_get_string(settings, "SentenceCompletion", "Model", nullptr);
        if (model && *model)
            openai.model = model;
        g_free(model);
        auto* key = g_key_file_get_string(settings, "SentenceCompletion", "APIKey", nullptr);
        openai.api_key = key ? key : "";
        g_free(key);
    }

    void show_settings() {
        const auto path = settings_path();
        auto* settings = g_key_file_new();
        g_key_file_load_from_file(settings, path.c_str(), G_KEY_FILE_NONE, nullptr);
        auto* dialog = gtk_dialog_new_with_buttons("Editor Settings", GTK_WINDOW(window),
            GTK_DIALOG_MODAL, "_Cancel", GTK_RESPONSE_CANCEL, "_Apply", GTK_RESPONSE_APPLY, nullptr);
        gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_APPLY);

        auto* grid = gtk_grid_new();
        gtk_grid_set_row_spacing(GTK_GRID(grid), 12);
        gtk_grid_set_column_spacing(GTK_GRID(grid), 16);
        gtk_container_set_border_width(GTK_CONTAINER(grid), 16);
        gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), grid);

        const auto add_row = [&](const char* title, GtkWidget* control, int row) {
            auto* label = gtk_label_new(title);
            gtk_label_set_xalign(GTK_LABEL(label), 0);
            gtk_label_set_mnemonic_widget(GTK_LABEL(label), control);
            gtk_grid_attach(GTK_GRID(grid), label, 0, row, 1, 1);
            gtk_widget_set_hexpand(control, TRUE);
            gtk_widget_set_halign(control, GTK_ALIGN_FILL);
            gtk_grid_attach(GTK_GRID(grid), control, 1, row, 1, 1);
        };

        auto* font = gtk_font_button_new();
        auto* chooser = GTK_FONT_CHOOSER(font);
        gtk_font_chooser_set_level(chooser, static_cast<GtkFontChooserLevel>(
            GTK_FONT_CHOOSER_LEVEL_FAMILY | GTK_FONT_CHOOSER_LEVEL_SIZE));
        auto* saved_font = g_key_file_get_string(settings, "Editor", "Font", nullptr);
        if (saved_font && g_utf8_validate(saved_font, -1, nullptr))
            gtk_font_chooser_set_font(chooser, saved_font);
        g_free(saved_font);
        add_row("Font family and size", font, 0);

        const auto color_button = [&](const char* key, const char* theme_color, const char* fallback) {
            GdkRGBA rgba;
            gdk_rgba_parse(&rgba, fallback);
            gtk_style_context_lookup_color(gtk_widget_get_style_context(view), theme_color, &rgba);
            auto* saved = g_key_file_get_string(settings, "Editor", key, nullptr);
            if (saved)
                gdk_rgba_parse(&rgba, saved);
            g_free(saved);
            return gtk_color_button_new_with_rgba(&rgba);
        };
        auto* text = color_button("TextColor", "theme_text_color", "black");
        auto* background = color_button("BackgroundColor", "theme_base_color", "white");
        add_row("Text color", text, 1);
        add_row("Background color", background, 2);

        auto* image = gtk_file_chooser_button_new("Choose Background Image", GTK_FILE_CHOOSER_ACTION_OPEN);
        auto* filter = gtk_file_filter_new();
        gtk_file_filter_set_name(filter, "Images");
        gtk_file_filter_add_pixbuf_formats(filter);
        gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(image), filter);
        auto* saved_image = g_key_file_get_string(settings, "Editor", "BackgroundImage", nullptr);
        if (saved_image)
            gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(image), saved_image);
        g_free(saved_image);
        add_row("Background image", image, 3);
        auto* clear = gtk_button_new_with_label("Clear image");
        gtk_grid_attach(GTK_GRID(grid), clear, 2, 3, 1, 1);
        g_signal_connect_swapped(clear, "clicked", G_CALLBACK(gtk_file_chooser_unselect_all), image);

        auto* provider = gtk_combo_box_text_new();
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(provider), "Local llama.cpp");
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(provider), "OpenAI");
        gtk_combo_box_set_active(GTK_COMBO_BOX(provider), use_openai ? 1 : 0);
        add_row("Sentence completion", provider, 4);

        auto* model = gtk_entry_new();
        gtk_entry_set_text(GTK_ENTRY(model), openai.model.c_str());
        add_row("OpenAI model", model, 5);
        auto* key = gtk_entry_new();
        gtk_entry_set_visibility(GTK_ENTRY(key), FALSE);
        gtk_entry_set_input_purpose(GTK_ENTRY(key), GTK_INPUT_PURPOSE_PASSWORD);
        gtk_entry_set_text(GTK_ENTRY(key), openai.api_key.c_str());
        gtk_entry_set_placeholder_text(GTK_ENTRY(key), "Uses OPENAI_API_KEY if blank");
        add_row("OpenAI API key", key, 6);

        auto* notice = gtk_label_new(
            "When OpenAI is selected, sentence completion can send all draft text before the caret to OpenAI.");
        gtk_label_set_line_wrap(GTK_LABEL(notice), TRUE);
        gtk_label_set_xalign(GTK_LABEL(notice), 0);
        gtk_grid_attach(GTK_GRID(grid), notice, 0, 7, 3, 1);

        auto* automatic = gtk_check_button_new_with_label("Suggest after a typing pause");
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(automatic), automatic_sentence);
        add_row("Automatic AI completion", automatic, 8);

        gtk_widget_show_all(grid);
        while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_APPLY) {
            const bool cloud = gtk_combo_box_get_active(GTK_COMBO_BOX(provider)) == 1;
            auto* model_text = g_strdup(gtk_entry_get_text(GTK_ENTRY(model)));
            auto* key_text = g_strdup(gtk_entry_get_text(GTK_ENTRY(key)));
            const std::string model_value = g_strstrip(model_text);
            const std::string key_value = g_strstrip(key_text);
            g_free(model_text);
            g_free(key_text);
            if (cloud && model_value.empty()) {
                show_error("OpenAI model required", "Enter a model name to use OpenAI.");
                continue;
            }
            if (!std::all_of(key_value.begin(), key_value.end(), [](unsigned char character) {
                    return character > 32 && character < 127;
                })) {
                show_error("Invalid OpenAI API key", "Paste the API key without spaces.");
                continue;
            }
            auto* filename = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(image));
            if (filename && !gdk_pixbuf_get_file_info(filename, nullptr, nullptr)) {
                show_error("Could not open background image", "Choose a readable image file.");
                g_free(filename);
                continue;
            }
            if (filename)
                g_key_file_set_string(settings, "Editor", "BackgroundImage", filename);
            else
                g_key_file_remove_key(settings, "Editor", "BackgroundImage", nullptr);
            g_free(filename);

            auto* selected_font = gtk_font_chooser_get_font(chooser);
            if (selected_font) {
                g_key_file_set_string(settings, "Editor", "Font", selected_font);
                g_free(selected_font);
            }
            for (const auto& [key, button] : std::array<std::pair<const char*, GtkWidget*>, 2>{{
                     {"TextColor", text}, {"BackgroundColor", background}}}) {
                GdkRGBA rgba;
                gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(button), &rgba);
                auto* value = gdk_rgba_to_string(&rgba);
                g_key_file_set_string(settings, "Editor", key, value);
                g_free(value);
            }
            g_key_file_set_boolean(settings, "SentenceCompletion", "Automatic",
                gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(automatic)));
            g_key_file_set_string(settings, "SentenceCompletion", "Provider", cloud ? "OpenAI" : "Local");
            g_key_file_set_string(settings, "SentenceCompletion", "Model", model_value.c_str());
            if (key_value.empty())
                g_key_file_remove_key(settings, "SentenceCompletion", "APIKey", nullptr);
            else
                g_key_file_set_string(settings, "SentenceCompletion", "APIKey", key_value.c_str());

            auto* directory = g_path_get_dirname(path.c_str());
            const bool directory_ready = g_mkdir_with_parents(directory, 0700) == 0;
            g_free(directory);
            gsize length = 0;
            auto* data = g_key_file_to_data(settings, &length, nullptr);
            auto* file = g_file_new_for_path(path.c_str());
            const bool saved = directory_ready && g_file_replace_contents(file, data, length,
                nullptr, FALSE, static_cast<GFileCreateFlags>(G_FILE_CREATE_PRIVATE |
                    G_FILE_CREATE_REPLACE_DESTINATION), nullptr, nullptr, nullptr);
            g_object_unref(file);
            g_free(data);
            if (saved) {
                apply_appearance(settings);
                load_sentence_settings(settings);
                cancel_sentence();
                break;
            }
            show_error("Could not save editor settings", path.c_str());
        }
        gtk_widget_destroy(dialog);
        g_key_file_unref(settings);
    }

    std::string choose_file(GtkFileChooserAction action) {
        const bool saving = action == GTK_FILE_CHOOSER_ACTION_SAVE;
        auto* dialog = gtk_file_chooser_dialog_new(saving ? "Save Story" : "Open Story",
            GTK_WINDOW(window), action, "_Cancel", GTK_RESPONSE_CANCEL,
            saving ? "_Save" : "_Open", GTK_RESPONSE_ACCEPT, nullptr);
        auto* chooser = GTK_FILE_CHOOSER(dialog);
        auto* filter = gtk_file_filter_new();
        gtk_file_filter_set_name(filter, "HTML documents");
        gtk_file_filter_add_pattern(filter, "*.html");
        gtk_file_filter_add_pattern(filter, "*.htm");
        gtk_file_chooser_add_filter(chooser, filter);
        if (saving) {
            gtk_file_chooser_set_do_overwrite_confirmation(chooser, TRUE);
            if (filename.empty())
                gtk_file_chooser_set_current_name(chooser, "Untitled.html");
            else
                gtk_file_chooser_set_filename(chooser, filename.c_str());
        }
        std::string chosen;
        if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
            gchar* path = gtk_file_chooser_get_filename(chooser);
            if (path)
                chosen = path;
            g_free(path);
        }
        gtk_widget_destroy(dialog);
        return chosen;
    }

    bool save(bool save_as = false) {
        const auto path = save_as || filename.empty() ? choose_file(GTK_FILE_CHOOSER_ACTION_SAVE) : filename;
        if (path.empty())
            return false;
        const auto document = read_buffer(buffer);
        const auto html = to_html(document);
        GError* error = nullptr;
        auto* file = g_file_new_for_path(path.c_str());
        const bool saved = g_file_replace_contents(file, html.data(), html.size(), nullptr, FALSE,
            G_FILE_CREATE_NONE, nullptr, nullptr, &error);
        g_object_unref(file);
        if (!saved) {
            show_error("Could not save the story", error->message);
            g_error_free(error);
            return false;
        }
        filename = path;
        saved_revision = revision;
        update_title();
        learn_saved_document(path, document);
        return true;
    }

    bool can_discard() {
        if (revision == saved_revision)
            return true;
        auto* dialog = gtk_message_dialog_new(GTK_WINDOW(window), GTK_DIALOG_MODAL,
            GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "Save changes to this story?");
        gtk_dialog_add_buttons(GTK_DIALOG(dialog), "_Discard", GTK_RESPONSE_REJECT,
            "_Cancel", GTK_RESPONSE_CANCEL, "_Save", GTK_RESPONSE_ACCEPT, nullptr);
        gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
        const int response = gtk_dialog_run(GTK_DIALOG(dialog));
        gtk_widget_destroy(dialog);
        return response == GTK_RESPONSE_REJECT || (response == GTK_RESPONSE_ACCEPT && save());
    }

    void open() {
        cancel_sentence();
        if (!can_discard())
            return;
        const auto path = choose_file(GTK_FILE_CHOOSER_ACTION_OPEN);
        if (path.empty())
            return;
        gchar* text = nullptr;
        gsize length = 0;
        GError* error = nullptr;
        if (!g_file_get_contents(path.c_str(), &text, &length, &error)) {
            show_error("Could not open the story", error->message);
            g_error_free(error);
            return;
        }
        Document document;
        const bool parsed = from_html(std::string(text, length), document);
        g_free(text);
        if (!parsed) {
            show_error("Could not open the story", "Choose a UTF-8 HTML document.");
            return;
        }
        restoring = true;
        pending_format = false;
        write_buffer(buffer, document);
        auto position = cursor();
        gtk_text_buffer_get_start_iter(buffer, &position);
        gtk_text_buffer_place_cursor(buffer, &position);
        restoring = false;
        undo_stack.clear();
        redo_stack.clear();
        filename = path;
        revision = saved_revision = ++next_revision;
        set_suggestion({});
        sync_buttons();
        update_title();
    }

    gboolean key_press(GdkEventKey* event) {
        const auto modifiers = event->state & gtk_accelerator_get_default_mod_mask();
        if (modifiers == sentence_modifiers && gdk_keyval_to_lower(event->keyval) == sentence_key) {
            request_sentence();
            return TRUE;
        }
        if (modifiers == 0 && event->keyval == GDK_KEY_Escape &&
            (sentence_request || sentence_timer)) {
            cancel_sentence();
            return TRUE;
        }
        if (modifiers == GDK_CONTROL_MASK || modifiers == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) {
            const bool shift = modifiers & GDK_SHIFT_MASK;
            switch (gdk_keyval_to_lower(event->keyval)) {
            case GDK_KEY_o: if (!shift) { open(); return TRUE; } break;
            case GDK_KEY_s: save(shift); return TRUE;
            case GDK_KEY_b: if (!shift) { gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(bold_button),
                !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(bold_button))); return TRUE; } break;
            case GDK_KEY_i: if (!shift) { gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(italic_button),
                !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(italic_button))); return TRUE; } break;
            case GDK_KEY_z:
                if (shift)
                    restore(redo_stack, undo_stack);
                else
                    restore(undo_stack, redo_stack);
                return TRUE;
            case GDK_KEY_y: if (!shift) { restore(redo_stack, undo_stack); return TRUE; } break;
            }
        }
        if (!suggestion.empty()) {
            if (modifiers == 0 && event->keyval == GDK_KEY_Escape) {
                cancel_sentence();
                set_suggestion({});
                return TRUE;
            }
            if (modifiers == 0 && event->keyval == GDK_KEY_Tab) {
                accept(false);
                return TRUE;
            }
            if (modifiers == GDK_MOD1_MASK && event->keyval == GDK_KEY_Right) {
                accept(true);
                return TRUE;
            }
        }
        return FALSE;
    }

    void draw_suggestion(cairo_t* cr) {
        if (suggestion.empty() || !gtk_widget_has_focus(view))
            return;
        auto position = cursor();
        auto* text_view = GTK_TEXT_VIEW(view);
        GdkRectangle caret, visible;
        gtk_text_view_get_cursor_locations(text_view, &position, &caret, nullptr);
        gtk_text_view_get_visible_rect(text_view, &visible);
        int x, y, clip_x, clip_y;
        gtk_text_view_buffer_to_window_coords(text_view, GTK_TEXT_WINDOW_WIDGET,
                                               caret.x, caret.y, &x, &y);
        gtk_text_view_buffer_to_window_coords(text_view, GTK_TEXT_WINDOW_WIDGET,
                                               visible.x, visible.y, &clip_x, &clip_y);
        auto* layout = gtk_widget_create_pango_layout(view, suggestion.c_str());
        auto* style = gtk_widget_get_style_context(view);
        GdkRGBA color;
        gtk_style_context_get_color(style, gtk_widget_get_state_flags(view), &color);
        cairo_save(cr);
        cairo_rectangle(cr, clip_x, clip_y, visible.width, visible.height);
        cairo_clip(cr);
        int width, height;
        pango_layout_get_pixel_size(layout, &width, &height);
        const int right = clip_x + visible.width;
        if (suggestion.find_first_of("\r\n") != std::string::npos ||
            (!gtk_text_iter_ends_line(&position) && !gtk_text_iter_is_end(&position)) ||
            x + width > right - gtk_text_view_get_right_margin(text_view)) {
            constexpr int padding = 4;
            const int available_width = std::max(1, visible.width - 2 * padding);
            if (width > available_width) {
                pango_layout_set_width(layout, available_width * PANGO_SCALE);
                pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
                pango_layout_get_pixel_size(layout, &width, &height);
            }

            x = std::clamp(x, clip_x + padding,
                           std::max(clip_x + padding, right - width - padding));
            const int above = y - clip_y;
            const int below = clip_y + visible.height - (y + caret.height);
            const int preferred_y = above >= height + 2 * padding || above > below
                ? y - height - padding
                : y + caret.height + padding;
            y = std::clamp(preferred_y, clip_y + padding,
                           std::max(clip_y + padding, clip_y + visible.height - height - padding));
            gtk_style_context_save(style);
            gtk_style_context_add_class(style, GTK_STYLE_CLASS_TOOLTIP);
            gtk_render_background(style, cr, x - padding, y - padding,
                                  width + 2 * padding, height + 2 * padding);
            gtk_render_frame(style, cr, x - padding, y - padding,
                             width + 2 * padding, height + 2 * padding);
            gtk_style_context_get_color(style, gtk_widget_get_state_flags(view), &color);
            gtk_style_context_restore(style);
            cairo_set_source_rgba(cr, color.red, color.green, color.blue, 1);
        } else {
            cairo_set_source_rgba(cr, color.red, color.green, color.blue, 0.45);
        }
        cairo_move_to(cr, x, y);
        pango_cairo_show_layout(cr, layout);
        cairo_restore(cr);
        g_object_unref(layout);
    }
};

void activate(GtkApplication* app, gpointer options) {
    if (auto* existing = gtk_application_get_active_window(app)) {
        gtk_window_present(existing);
        return;
    }
    auto* editor = new Editor;
    editor->show_model_response = options && *static_cast<const gboolean*>(options);
    editor->window = gtk_application_window_new(app);
    g_object_set_data_full(G_OBJECT(editor->window), "editor", editor,
                           [](gpointer data) { delete static_cast<Editor*>(data); });
    gtk_window_set_default_size(GTK_WINDOW(editor->window), 850, 650);

    auto* header = gtk_header_bar_new();
    editor->header = GTK_HEADER_BAR(header);
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), "StoryFlow");
    gtk_window_set_titlebar(GTK_WINDOW(editor->window), header);

    auto* open = gtk_button_new_with_label("Open");
    auto* save = gtk_button_new_with_label("Save");
    auto* save_as = gtk_button_new_with_label("Save As");
    auto* settings = gtk_button_new_with_label("Settings");
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), settings);
    g_signal_connect(settings, "clicked",
        G_CALLBACK(+[](GtkButton*, Editor* e) { e->show_settings(); }), editor);
    for (auto* button : {open, save, save_as})
        gtk_header_bar_pack_start(GTK_HEADER_BAR(header), button);
    editor->bold_button = gtk_toggle_button_new_with_label("Bold");
    editor->italic_button = gtk_toggle_button_new_with_label("Italic");
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), editor->italic_button);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), editor->bold_button);

    auto* profiles = gtk_combo_box_text_new();
    auto* profile_combo = GTK_COMBO_BOX_TEXT(profiles);
    gtk_widget_set_tooltip_text(profiles, "Writing profile for vocabulary and phrase learning");
    gtk_combo_box_text_append(profile_combo, "", "Learning off");
    for (const auto* name : writing_profiles)
        gtk_combo_box_text_append(profile_combo, name, name);
    const auto selected = editor->profiles.selected();
    if (gtk_combo_box_set_active_id(GTK_COMBO_BOX(profiles), selected.c_str()))
        editor->active_profile = selected;
    else
        gtk_combo_box_set_active(GTK_COMBO_BOX(profiles), 0);
    editor->load_profile();
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), profiles);
    g_signal_connect(profiles, "changed",
        G_CALLBACK(+[](GtkComboBox* combo, Editor* e) {
            e->change_profile(gtk_combo_box_get_active_id(combo));
        }), editor);

    auto* scroll = gtk_scrolled_window_new(nullptr, nullptr);
    editor->view = gtk_text_view_new();
    auto* view = GTK_TEXT_VIEW(editor->view);
    gtk_style_context_add_provider(gtk_widget_get_style_context(editor->view),
        GTK_STYLE_PROVIDER(editor->editor_css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    auto* appearance = g_key_file_new();
    if (g_key_file_load_from_file(appearance, settings_path().c_str(), G_KEY_FILE_NONE, nullptr)) {
        editor->apply_appearance(appearance);
        editor->load_sentence_settings(appearance);
    }
    g_key_file_unref(appearance);
    gtk_text_view_set_wrap_mode(view, GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(view, 32);
    gtk_text_view_set_right_margin(view, 32);
    gtk_text_view_set_top_margin(view, 24);
    gtk_text_view_set_bottom_margin(view, 24);
    editor->buffer = gtk_text_view_get_buffer(view);
    gtk_text_buffer_create_tag(editor->buffer, "bold", "weight", PANGO_WEIGHT_BOLD, nullptr);
    gtk_text_buffer_create_tag(editor->buffer, "italic", "style", PANGO_STYLE_ITALIC, nullptr);
    gtk_container_add(GTK_CONTAINER(scroll), editor->view);
    auto* layout = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_pack_start(GTK_BOX(layout), scroll, TRUE, TRUE, 0);
    auto* status = gtk_label_new(nullptr);
    editor->sentence_status = GTK_LABEL(status);
    gtk_label_set_xalign(editor->sentence_status, 0);
    gtk_label_set_ellipsize(editor->sentence_status, PANGO_ELLIPSIZE_END);
    gtk_widget_set_margin_start(status, 12);
    gtk_widget_set_margin_end(status, 12);
    gtk_widget_set_margin_top(status, 4);
    gtk_widget_set_margin_bottom(status, 4);
    gtk_box_pack_start(GTK_BOX(layout), status, FALSE, FALSE, 0);
    editor->set_sentence_status("Idle");
    gtk_container_add(GTK_CONTAINER(editor->window), layout);

    g_signal_connect(open, "clicked", G_CALLBACK(+[](GtkButton*, Editor* e) { e->open(); }), editor);
    g_signal_connect(save, "clicked", G_CALLBACK(+[](GtkButton*, Editor* e) { e->save(); }), editor);
    g_signal_connect(save_as, "clicked", G_CALLBACK(+[](GtkButton*, Editor* e) { e->save(true); }), editor);
    g_signal_connect(editor->bold_button, "toggled",
        G_CALLBACK(+[](GtkToggleButton*, Editor* e) { e->toggle_style("bold"); }), editor);
    g_signal_connect(editor->italic_button, "toggled",
        G_CALLBACK(+[](GtkToggleButton*, Editor* e) { e->toggle_style("italic"); }), editor);
    g_signal_connect(editor->buffer, "begin-user-action",
        G_CALLBACK(+[](GtkTextBuffer*, Editor* e) { e->begin_action(); }), editor);
    g_signal_connect(editor->buffer, "end-user-action",
        G_CALLBACK(+[](GtkTextBuffer*, Editor* e) { e->end_action(); }), editor);
    g_signal_connect(editor->buffer, "changed",
        G_CALLBACK(+[](GtkTextBuffer*, Editor* e) {
            if (e->restoring)
                return;
            if (e->in_action)
                e->edited_text |= !e->accepting_suggestion;
            else
                e->cancel_sentence();
        }), editor);
    g_signal_connect(editor->buffer, "insert-text",
        G_CALLBACK(+[](GtkTextBuffer*, GtkTextIter* position, gchar* text, gint bytes, Editor* e) {
            e->capitalize_after_period(position, text, bytes);
        }), editor);
    g_signal_connect_after(editor->buffer, "insert-text",
        G_CALLBACK(+[](GtkTextBuffer*, GtkTextIter* end, gchar* text, gint bytes, Editor* e) {
            e->style_insert(end, text, bytes);
        }), editor);
    g_signal_connect(editor->buffer, "mark-set",
        G_CALLBACK(+[](GtkTextBuffer* buffer, GtkTextIter*, GtkTextMark* mark, Editor* e) {
            if (e->restoring ||
                (mark != gtk_text_buffer_get_insert(buffer) &&
                 mark != gtk_text_buffer_get_selection_bound(buffer)))
                return;
            const auto position = e->cursor();
            if (!e->in_action && e->pending_format &&
                (gtk_text_iter_get_offset(&position) != e->pending_offset ||
                 gtk_text_buffer_get_has_selection(buffer)))
                e->pending_format = false;
            e->cancel_sentence();
            e->set_suggestion({});
            e->sync_buttons();
        }), editor);
    g_signal_connect(editor->view, "focus-out-event",
        G_CALLBACK(+[](GtkWidget*, GdkEventFocus*, Editor* e) -> gboolean {
            e->cancel_sentence();
            return FALSE;
        }), editor);
    g_signal_connect(editor->view, "preedit-changed",
        G_CALLBACK(+[](GtkTextView*, const gchar* preedit, Editor* e) {
            if (*preedit)
                e->cancel_sentence();
        }), editor);
    g_signal_connect(editor->view, "key-press-event",
        G_CALLBACK(+[](GtkWidget*, GdkEventKey* event, Editor* e) -> gboolean {
            return e->key_press(event);
        }), editor);
    g_signal_connect_after(editor->view, "draw",
        G_CALLBACK(+[](GtkWidget*, cairo_t* cr, Editor* e) -> gboolean {
            e->draw_suggestion(cr);
            return FALSE;
        }), editor);
    g_signal_connect(editor->window, "delete-event",
        G_CALLBACK(+[](GtkWidget*, GdkEvent*, Editor* e) -> gboolean {
            return !e->can_discard();
        }), editor);

    g_signal_connect(editor->window, "destroy",
        G_CALLBACK(+[](GtkWidget*, Editor* e) {
            e->lifetime.reset();
            g_clear_handle_id(&e->sentence_timer, g_source_remove);
            if (e->sentence_request)
                g_cancellable_cancel(e->sentence_request);
        }), editor);

    editor->update_title();
    gtk_widget_show_all(editor->window);
    gtk_widget_grab_focus(editor->view);
}

}

#ifndef STORYFLOW_EDITOR_TEST
int main(int argc, char** argv) {
    auto* app = gtk_application_new("io.github.djshaji.StoryFlow", static_cast<GApplicationFlags>(0));
    gboolean show_model_response = FALSE;
    const GOptionEntry options[] = {
        {"show-model-response", 0, G_OPTION_FLAG_NONE, G_OPTION_ARG_NONE, &show_model_response,
         "Print local model requests and responses to the terminal", nullptr},
        {nullptr, 0, G_OPTION_FLAG_NONE, G_OPTION_ARG_NONE, nullptr, nullptr, nullptr}
    };
    g_application_add_main_option_entries(G_APPLICATION(app), options);
    g_signal_connect(app, "activate", G_CALLBACK(activate), &show_model_response);
    const int result = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return result;
}

#endif
