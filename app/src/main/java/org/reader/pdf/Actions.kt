package org.reader.pdf

import android.app.Activity
import android.content.*
import android.view.Menu
import android.widget.Toast

/* what can be done with selected text; shared by page view and reflow view */
object Actions {
    const val COPY = 1
    const val GEMINI = 2
    const val DICT = 3
    private const val GEMINI_APP = "com.google.android.apps.bard"
    /* Android limits the size of one transaction; larger clipboards or intents crash */
    const val MAX_CLIP = 100_000
    private const val MAX_SHARE = 20_000

    private val brokenWord = Regex("(\\p{L})[-\u00ad\u2010]\\s*\\n\\s*(\\p{Ll})")
    private val space = Regex("\\s+")

    /* the term to look up, or null unless the selection is one or two words (a-b counts as one) */
    fun term(raw: String): String? {
        if (raw.length > 80) return null
        val t = raw.replace(brokenWord, "$1$2").replace("\u00ad", "").replace(space, " ").trim()
            .trim { !it.isLetterOrDigit() }
        val words = t.split(' ')
        return if (t.isNotEmpty() && words.size <= 2 && words.all { w -> w.any { it.isLetter() } }) t else null
    }

    fun addTo(menu: Menu, withCopy: Boolean) {
        if (withCopy) menu.add(0, COPY, 0, "Copy")
        menu.add(0, GEMINI, 1, "Ask Gemini")
        menu.add(0, DICT, 2, "Dictionary").isVisible = false
    }

    fun run(act: Activity, id: Int, text: String) {
        if (text.isBlank()) return toast(act, "No text in selection")
        when (id) {
            COPY -> copy(act, text)
            GEMINI -> gemini(act, text)
            DICT -> term(text)?.let { dictionary(act, it) }
        }
    }

    private fun toast(c: Context, s: String) = Toast.makeText(c, s, Toast.LENGTH_LONG).show()

    private fun copy(act: Activity, text: String) {
        val cm = act.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
        cm.setPrimaryClip(ClipData.newPlainText("pdf", text.take(MAX_CLIP)))
        if (text.length > MAX_CLIP) toast(act, "Selection too long: copied the first part only")
    }

    private fun start(act: Activity, i: Intent) =
        try { act.startActivity(i); true }
        catch (e: ActivityNotFoundException) { false }
        catch (e: SecurityException) { false }

    /* Android offers no way to request a new or temporary Gemini chat, so the text is
       also copied: open a temporary chat in Gemini and paste. */
    private fun gemini(act: Activity, text: String) {
        copy(act, text)
        val send = Intent(Intent.ACTION_SEND).setType("text/plain")
            .putExtra(Intent.EXTRA_TEXT, text.take(MAX_SHARE))
        if (start(act, Intent(send).setPackage(GEMINI_APP))) toast(act, "Also copied, to paste into a temporary chat")
        else start(act, Intent.createChooser(send, "Gemini not found. Send to"))
    }

    private fun dictionary(act: Activity, word: String) {
        val tries = listOf(
            Intent("android.intent.action.DEFINE").putExtra(Intent.EXTRA_TEXT, word),
            Intent("colordict.intent.action.SEARCH").putExtra("EXTRA_QUERY", word),   /* ColorDict, GoldenDict */
            Intent(Intent.ACTION_PROCESS_TEXT).setType("text/plain")
                .putExtra(Intent.EXTRA_PROCESS_TEXT, word)
                .putExtra(Intent.EXTRA_PROCESS_TEXT_READONLY, true))
        if (tries.none { start(act, it) }) toast(act, "No dictionary app found")
    }
}
