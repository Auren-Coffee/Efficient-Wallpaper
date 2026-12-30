# PurePDF review notes

**Status:** the changed code has not been compiled or run. The `bug-hunt` workflow is its first build and test, and is itself untried.

## New selection menu
- **Copy**, **Ask Gemini**, **Dictionary** (shown only for one or two words; `well-known` counts as one, and a word split over two lines is rejoined). Added to both page view and reflow view.
- **Ask Gemini** shares the text to the Gemini app. Android has no public way to force a new or temporary chat, so the text is also copied: open a temporary chat and paste.
- **Dictionary** tries the DEFINE action, then the ColorDict/GoldenDict action, then any app that handles selected text. It depends on what your dictionary app supports.

## Fixed: reproduced on the original code
- Long press then Copy gave empty text, because the snapped word ends were never returned to the app.
- Text in a monospaced font went into the reflow HTML unescaped, so a PDF could inject script.
- Code blocks lost their line breaks.

## Fixed: found by reading the code
- Reflow view: DOM storage was off, which stops the reader script (contents, search, settings, image zoom).
- Reflow search re-read book text as HTML.
- Two open PDFs shared one native document and one cache file.
- No `onDestroy` cleanup: threads, document, WebView and reflow process were left behind.
- A page that failed to render was retried forever.
- Dragging a selection handle also scrolled the page.
- MuPDF devices leaked when a page threw; a document leaked on reflow errors.
- Dangling pointer if one of two `realloc` calls failed; unchecked `malloc`; locals not protected across `fz_try`.
- Read past the end of short strings in list detection.
- Inconsistent sort comparator; a failed HTML write was reported as success.
- Large copies could crash the app (clipboard limit).

## Still open
- Selection can stutter while a page is rendering (one lock per document).
- Code indentation is still lost in reflow.
- Two adjacent callout boxes can merge into one.
- Very large figures in reflow can use a lot of memory.

## Running the checks
1. Put the contents of the `purepdf` folder at the root of your GitHub repo, including the hidden `.github` folder.
2. Pushing starts `bug-hunt`; it can also be started from the Actions tab.
3. Download the `bug-report` and `android-report` artifacts and upload them to the chat.

## What the checks do not cover
- Kotlin behaviour on a phone (leaks, gestures, Gemini and dictionary hand-off): only compile and lint.
- JNI glue in `pdf.c`: static analysis only.
- MuPDF is Ubuntu's build of 1.23.10 and is not instrumented, so fuzzing is shallower inside MuPDF.
- `clang-tidy` and the analyzers can report false positives.

No set of checks can find every bug.
