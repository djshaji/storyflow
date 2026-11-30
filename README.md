# StoryFlow

StoryFlow is a native Linux editor for writing fiction. The first build supports
bold and italic text, HTML documents, undo and redo, and offline word and phrase completion.

## Build on Debian or Ubuntu

```sh
sudo apt install build-essential cmake ninja-build pkg-config libgtk-3-dev libxml2-dev libsoup-3.0-dev libjson-glib-dev libsqlite3-dev
cmake -S . -B build -G Ninja
cmake --build build
./build/storyflow
```

Run the document tests with `ctest --test-dir build --output-on-failure` from a
graphical session, or prefix the command with `xvfb-run -a` in a headless session.

## Try it

- Use **Ctrl+B** and **Ctrl+I** to format a selection or toggle formatting before typing.
- Use **Ctrl+O**, **Ctrl+S**, and **Ctrl+Shift+S** to open, save, or save a copy as HTML.
- Type `whis` to try word completion. Use **Tab** or **Alt+Right** to accept
  the suggested ending, or **Esc** to dismiss it. Inline suggestions move to a
  small label at the caret when there is existing text or insufficient space.
- Type `he shook ` (including the trailing space) to try phrase completion.
  **Tab** accepts the entire phrase, **Alt+Right** takes the next word, and
  **Esc** dismisses the remaining suggestion. Each acceptance is one undo step.
- Use **Ctrl+Z** to undo and **Ctrl+Shift+Z** or **Ctrl+Y** to redo.

HTML import preserves text and bold and italic markup. Completion starts after
three letters and ranks words already used in the current draft first. Draft
vocabulary is calculated in memory and stays in the editor.

The built-in English vocabulary contains 7,789 words with frequency counts from
the public-domain [Project Gutenberg selections distributed by NLTK](https://github.com/nltk/nltk_data/blob/gh-pages/index.xml).
The table counts alphabetic ASCII tokens of at least four letters, folded to
lowercase and seen at least seven times in the Austen, Bryant, Burgess, Carroll,
Chesterton, Edgeworth, and Melville files.

Phrase completion uses up to two preceding words and offers at most three
words. The bundled table was generated from the same Gutenberg files. A
trigram needs six occurrences and 40% confidence, and a fallback bigram
needs twelve occurrences and 30% confidence. Rebuild it with
`python3 scripts/train_phrases.py gutenberg.zip > data/phrases.tsv`.

See [the implementation plan](docs/Plan.md) for the remaining milestones.

## Local sentence completion

Run llama.cpp's server with a small base GGUF model. Choose a model that fits
your available RAM.

```sh
llama-server -m /path/to/base-model.gguf --host 127.0.0.1 --port 8080
./build/storyflow
```

At the end of a line, press **Ctrl+Space**. StoryFlow uses the local server's tokenizer and
active context size to fit as much text before the caret as possible, keeping the
most recent text and reserving 64 tokens for the continuation. The continuation can span multiple lines.
**Tab** accepts it, **Esc** cancels or dismisses it,
and **Ctrl+Z** undoes acceptance. Typing or
moving the caret cancels an outstanding request. Word and phrase completion
work on their own when the server is stopped.

Set `STORYFLOW_LLAMA_PORT` for a different local port. Override the shortcut
with a GTK accelerator string, for example:

```sh
STORYFLOW_LLAMA_PORT=8081 STORYFLOW_SENTENCE_SHORTCUT='<Control><Shift>space' ./build/storyflow
```

To see the model output in the terminal, start the editor with
`./build/storyflow --show-model-response`. StoryFlow prints the request URL and
JSON payload, which includes the excerpt from your draft. When the request
finishes, it prints the HTTP status, full response body, and any generated text
or separate reasoning returned by the server.

## Automatic AI completion

In **Settings**, enable **Suggest after a typing pause**. At the end of a line,
StoryFlow requests a suggestion from the selected sentence provider after 1.2
seconds without typing. Typing again dismisses an AI suggestion, cancels pending
work, and restarts the delay. **Ctrl+Space** still requests a suggestion
immediately, and **Esc** cancels or dismisses it. With OpenAI selected, automatic
requests send draft context to OpenAI and count toward API usage.

## OpenAI sentence completion

Open **Settings**, set **Sentence completion** to **OpenAI**, and enter your
API key and model. The default is `gpt-4.1-mini`. You can leave the key field
blank to use the `OPENAI_API_KEY` environment variable. An entered key is saved
in the user-private StoryFlow settings file as plain text.

Press **Ctrl+Space** at the end of a line to send the draft before the caret to
OpenAI. If the selected model rejects the input for exceeding its context window,
StoryFlow trims the oldest text and retries. The request reserves 128 tokens for
the continuation. API usage is billed by OpenAI. Select **Local llama.cpp** in Settings
to run sentence completion locally. Word and phrase suggestions work offline
with either setting.

## Persistent writing profiles

Choose **Fiction**, **Literary fiction**, **Academic**, or **Personal** from the
toolbar. StoryFlow learns words and short phrase counts when you save a document
under the selected profile, and remembers your selection when you reopen the app.
Each profile keeps its own counts. Re-saving the same path updates that
document's contribution. Saving a copy under another path creates a separate
contribution.

**Learning off** is the default. Switch back to it to pause learning and use
the built-in and current-draft suggestions. Opening a document or dismissing a
suggestion does not add it to a profile.

StoryFlow keeps the counts and document paths on your machine in
`${XDG_DATA_HOME:-$HOME/.local/share}/storyflow/profiles.sqlite3`. The database
stores words and short phrase counts rather than whole manuscripts.
