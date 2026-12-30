package org.reader.pdf

import android.app.Activity
import android.graphics.*
import android.os.Bundle
import android.util.LruCache
import android.view.*
import android.webkit.*
import android.widget.*
import org.json.JSONTokener
import java.io.File
import java.util.UUID
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit

object Native {
    init { System.loadLibrary("pdf") }
    external fun open(path: String): Long
    external fun close(doc: Long)
    external fun pages(doc: Long): Int
    external fun size(doc: Long, page: Int): FloatArray
    external fun render(doc: Long, page: Int, bmp: Bitmap, dark: Boolean): Boolean
    external fun select(doc: Long, page: Int, ax: Float, ay: Float, bx: Float, by: Float, word: Boolean): FloatArray
    external fun text(doc: Long, page: Int, ax: Float, ay: Float, bx: Float, by: Float): ByteArray
}

class Main : Activity() {
    private val worker = Executors.newSingleThreadExecutor()
    private lateinit var root: FrameLayout
    private lateinit var pages: Pages
    private var web: WebView? = null
    private var file: File? = null
    private var reflow = false
    private var reflowing = false
    @Volatile private var process: Process? = null
    private var dark = false
    /* unique names: two open documents must not overwrite each other */
    private val id = UUID.randomUUID().toString()
    private val pdf by lazy { File(cacheDir, "$id.pdf") }
    private val html by lazy { File(cacheDir, "$id.html") }
    private val log by lazy { File(cacheDir, "$id.log") }

    override fun onCreate(b: Bundle?) {
        super.onCreate(b)
        /* files left behind when the process was killed */
        cacheDir.listFiles()?.filter { it.lastModified() < System.currentTimeMillis() - 86_400_000 }?.forEach { it.delete() }
        dark = getPreferences(0).getBoolean("dark", false)
        root = FrameLayout(this); pages = Pages(this); pages.dark = dark
        root.addView(pages); setContentView(root)
        /* leftovers from a killed process */
        cacheDir.listFiles()?.filter { System.currentTimeMillis() - it.lastModified() > 86_400_000 }?.forEach { it.delete() }
        val uri = intent.data ?: return finish()
        worker.execute {
            try {
                contentResolver.openInputStream(uri)!!.use { i -> pdf.outputStream().use { i.copyTo(it) } }
                val doc = Native.open(pdf.path)
                if (doc == 0L) error("unreadable or password protected")
                val n = Native.pages(doc)
                val first = Native.size(doc, 0)
                runOnUiThread {
                    if (isDestroyed) Native.close(doc) else { file = pdf; pages.load(doc, n, first) }
                }
                if (isDestroyed) pdf.delete()
            } catch (e: Exception) {
                runOnUiThread { if (!isDestroyed) { toast("Cannot open PDF: ${e.message}"); finish() } }
            }
        }
    }

    override fun onDestroy() {
        process?.destroyForcibly()
        pages.close()
        web?.let { root.removeView(it); it.destroy() }
        web = null
        worker.shutdown()
        pdf.delete(); html.delete(); log.delete()
        super.onDestroy()
    }

    private fun toast(s: String) = Toast.makeText(this, s, Toast.LENGTH_LONG).show()

    override fun onCreateOptionsMenu(m: Menu): Boolean {
        m.add(0, 1, 0, "Reflow mode").isCheckable = true
        m.add(0, 2, 1, "Dark reader").isCheckable = true
        return true
    }
    override fun onPrepareOptionsMenu(m: Menu): Boolean {
        m.findItem(1).isChecked = reflow; m.findItem(2).isChecked = dark
        return true
    }
    override fun onOptionsItemSelected(i: MenuItem): Boolean {
        when (i.itemId) {
            1 -> { reflow = !reflow; if (reflow) showReflow() else showPages() }
            2 -> {
                dark = !dark; getPreferences(0).edit().putBoolean("dark", dark).apply()
                pages.setDarkMode(dark); paintWeb()
            }
        }
        return true
    }

    private fun showPages() { web?.visibility = View.GONE; pages.visibility = View.VISIBLE }

    /* reflow.c runs as its own process: fresh globals each time, and a crash cannot take the app down */
    private fun showReflow() {
        val f = file ?: run { reflow = false; return }
        web?.let { it.visibility = View.VISIBLE; pages.visibility = View.GONE; pages.clearSelection(); return }
        if (reflowing) return
        reflowing = true
        toast("Reflowing…")
        worker.execute {
            val ok = try {
                html.delete()
                val p = ProcessBuilder("${applicationInfo.nativeLibraryDir}/libreflow.so", f.path, html.path)
                    .redirectErrorStream(true).redirectOutput(log).start()
                process = p
                if (isDestroyed) p.destroyForcibly()
                val done = p.waitFor(10, TimeUnit.MINUTES)
                if (!done) p.destroyForcibly()
                done && p.exitValue() == 0 && html.exists()
            } catch (e: Exception) { false }
            process = null
            runOnUiThread {
                reflowing = false
                if (isDestroyed) { html.delete(); return@runOnUiThread }
                if (!ok) { reflow = false; toast("Reflow failed"); return@runOnUiThread }
                val w = BookView(this)
                w.settings.javaScriptEnabled = true
                w.settings.domStorageEnabled = true      /* without it the reader script dies on load */
                w.settings.allowFileAccess = true
                w.settings.allowContentAccess = false
                w.webViewClient = object : WebViewClient() {
                    override fun shouldOverrideUrlLoading(v: WebView?, r: WebResourceRequest?) = true
                    override fun onPageFinished(v: WebView?, url: String?) = paintWeb()
                }
                web = w; root.addView(w)
                w.loadUrl("file://${html.path}")
                if (reflow) { pages.clearSelection(); pages.visibility = View.GONE } else w.visibility = View.GONE
            }
        }
    }

    private fun paintWeb() {
        val css = if (dark) "html,body,main,header,footer{background:#121212!important}" +
            "body,p,h1,h2,h3,h4,li,td,th,span,button{color:#ddd!important}img{filter:none!important}" else ""
        web?.evaluateJavascript("(()=>{let s=document.getElementById('app-dark')||document.head.appendChild(" +
            "Object.assign(document.createElement('style'),{id:'app-dark'}));s.textContent='$css'})()", null)
    }
}

/* adds Ask Gemini and Dictionary to the WebView's own selection toolbar (which already has Copy) */
class BookView(private val act: Activity) : WebView(act) {
    private fun selection(done: (String) -> Unit) =
        evaluateJavascript("window.getSelection().toString()") { json ->
            done(JSONTokener(json ?: "\"\"").nextValue() as? String ?: "")
        }

    override fun startActionMode(callback: ActionMode.Callback, type: Int): ActionMode? =
        super.startActionMode(object : ActionMode.Callback2() {
            override fun onCreateActionMode(m: ActionMode, menu: Menu) = callback.onCreateActionMode(m, menu)
            override fun onPrepareActionMode(m: ActionMode, menu: Menu): Boolean {
                callback.onPrepareActionMode(m, menu)
                if (menu.findItem(Actions.GEMINI) == null) Actions.addTo(menu, false)
                selection { text ->
                    val item = menu.findItem(Actions.DICT) ?: return@selection
                    val show = Actions.term(text) != null
                    if (item.isVisible != show) { item.isVisible = show; m.invalidate() }
                }
                return true
            }
            override fun onActionItemClicked(m: ActionMode, i: MenuItem): Boolean {
                if (i.groupId == 0 && (i.itemId == Actions.GEMINI || i.itemId == Actions.DICT)) {
                    selection { Actions.run(act, i.itemId, it); m.finish() }
                    return true
                }
                return callback.onActionItemClicked(m, i)
            }
            override fun onDestroyActionMode(m: ActionMode) = callback.onDestroyActionMode(m)
            override fun onGetContentRect(m: ActionMode, v: View?, out: Rect) {
                if (callback is ActionMode.Callback2) callback.onGetContentRect(m, v, out)
                else super.onGetContentRect(m, v, out)
            }
        }, type)
}

/* continuous, gapless pages; only what is near the screen gets rendered */
class Pages(private val act: Activity) : View(act) {
    var dark = false
    private var doc = 0L                  /* 0 = closed; touched on the UI thread only */
    private var count = 0
    private var sizes = arrayOf<FloatArray>()
    private val known = HashSet<Int>()
    private var zoom = 1f
    private var sx = 0f
    private var sy = 0f
    private val worker = Executors.newSingleThreadExecutor()
    private val pending = HashSet<String>()
    private val failed = HashSet<String>()      /* never retry in a loop */
    @Volatile private var nearFrom = 0
    @Volatile private var nearTo = 0
    private val cache = object : LruCache<Int, Pair<Bitmap, String>>(
        maxOf(Runtime.getRuntime().maxMemory() / 3, 96L shl 20).toInt()) {
        override fun sizeOf(k: Int, v: Pair<Bitmap, String>) = v.first.allocationByteCount
    }
    private val paint = Paint(Paint.FILTER_BITMAP_FLAG)
    private val hl = Paint().apply { color = 0x553390ff }
    private val knob = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = 0xff2979ff.toInt() }
    private val slop = ViewConfiguration.get(act).scaledTouchSlop

    /* selection ends: page, x, y in page units */
    private class Pt(var p: Int, var x: Float, var y: Float)
    private var a: Pt? = null
    private var b: Pt? = null
    private var drag: Pt? = null
    private var moved = false
    private var fromLongPress = false
    private var bar: ActionMode? = null
    private val quads = HashMap<Int, FloatArray>()
    private var downX = 0f
    private var downY = 0f
    private var fx = 0f
    private var fy = 0f

    private val scroller = OverScroller(act)
    private val pinch = ScaleGestureDetector(act, object : ScaleGestureDetector.SimpleOnScaleGestureListener() {
        override fun onScale(d: ScaleGestureDetector): Boolean {
            val old = zoom; zoom = (zoom * d.scaleFactor).coerceIn(1f, 3f)
            val k = zoom / old
            sx = (sx + d.focusX) * k - d.focusX; sy = (sy + d.focusY) * k - d.focusY
            clamp(); invalidate(); return true
        }
    })
    private val tap = GestureDetector(act, object : GestureDetector.SimpleOnGestureListener() {
        override fun onDown(e: MotionEvent): Boolean { scroller.forceFinished(true); return true }
        override fun onScroll(e1: MotionEvent?, e2: MotionEvent, dx: Float, dy: Float): Boolean {
            sx += dx; sy += dy; clamp(); bar?.invalidateContentRect(); invalidate(); return true
        }
        override fun onFling(e1: MotionEvent?, e2: MotionEvent, vx: Float, vy: Float): Boolean {
            scroller.fling(sx.toInt(), sy.toInt(), -vx.toInt(), -vy.toInt(), 0, maxOf(0f, maxX()).toInt(), 0, maxY().toInt())
            invalidate(); return true
        }
        override fun onLongPress(e: MotionEvent) {
            val p = at(e.x, e.y) ?: return
            if (doc == 0L) return
            val r = Native.select(doc, p.p, p.x, p.y, p.x, p.y, true)
            if (r.size < 8) return                        /* no text there */
            clearSelection()
            a = Pt(p.p, r[0], r[1]); b = Pt(p.p, r[2], r[3])   /* the snapped word ends */
            drag = b; moved = false; fromLongPress = true
            performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
            showBar(); invalidate()
        }
        override fun onSingleTapUp(e: MotionEvent): Boolean { clearSelection(); return true }
    })

    fun load(d: Long, n: Int, first: FloatArray) {
        doc = d; count = n; sizes = Array(n) { first }; known.add(0); invalidate()
    }

    fun close() {
        clearSelection()
        scroller.forceFinished(true)
        val d = doc; doc = 0L; count = 0
        cache.evictAll()
        /* queued renders and copies still use the handle, so close behind them */
        nearFrom = 0; nearTo = -1
        if (d != 0L) worker.execute { Native.close(d) }
        worker.shutdown()
    }

    fun setDarkMode(d: Boolean) { dark = d; failed.clear(); cache.evictAll(); invalidate() }

    private fun pw() = width * zoom
    private fun ph(i: Int) = pw() * sizes[i][1] / sizes[i][0]
    private fun top(i: Int): Float { var y = 0f; for (k in 0 until i) y += ph(k); return y }
    private fun maxX() = pw() - width
    private fun maxY() = maxOf(0f, top(count) - height)
    private fun clamp() { sx = sx.coerceIn(0f, maxOf(0f, maxX())); sy = sy.coerceIn(0f, maxY()) }

    override fun onSizeChanged(w: Int, h: Int, ow: Int, oh: Int) {
        if (ow > 0 && count > 0) { sx *= w.toFloat() / ow; sy *= w.toFloat() / ow; clamp() }
    }

    private fun at(x: Float, y: Float): Pt? {
        if (width == 0) return null
        var t = -sy
        for (i in 0 until count) {
            val h = ph(i)
            if (y < t + h || i == count - 1) {
                val s = sizes[i][0] / pw()
                return Pt(i, (x + sx) * s, (y - t) * s)
            }
            t += h
        }
        return null
    }

    override fun computeScroll() {
        if (scroller.computeScrollOffset()) {
            sx = scroller.currX.toFloat(); sy = scroller.currY.toFloat()
            bar?.invalidateContentRect(); postInvalidateOnAnimation()
        }
    }

    private fun request(i: Int) {
        val d = doc
        var w = minOf(pw().toInt(), 2400)
        val tag = "$i:$w:$dark"
        if (d == 0L || w <= 0 || cache.get(i)?.second == tag || tag in failed || !pending.add(tag)) return
        val night = dark
        worker.execute {
            if (i < nearFrom || i > nearTo) { post { pending.remove(tag); invalidate() }; return@execute }
            val s = Native.size(d, i)
            var h = (w.toDouble() * s[1] / s[0]).coerceIn(1.0, 1e6)
            val limit = 12e6                               /* pixels: 48 MB per bitmap */
            if (w * h > limit) { val k = Math.sqrt(limit / (w * h)); w = maxOf(1, (w * k).toInt()); h *= k }
            val bmp = try { Bitmap.createBitmap(w, maxOf(1, h.toInt()), Bitmap.Config.ARGB_8888) }
                      catch (e: OutOfMemoryError) { null }
            val ok = bmp != null && Native.render(d, i, bmp, night)
            post {
                pending.remove(tag)
                if (doc == 0L) return@post
                if (known.add(i)) {            // real size learnt: keep the screen from jumping
                    val before = ph(i); val above = top(i) + before <= sy
                    sizes[i] = s
                    if (above) sy += ph(i) - before
                }
                if (!ok) failed.add(tag) else if (night == dark) cache.put(i, Pair(bmp!!, tag))
                invalidate()
            }
        }
    }

    override fun onDraw(c: Canvas) {
        c.drawColor(if (dark) 0xff121212.toInt() else Color.WHITE)
        if (count == 0 || width == 0) return
        val sel = ordered()
        var t = -sy
        var first = -1
        for (i in 0 until count) {
            val h = ph(i)
            if (t > height * 2) break
            if (t + h > -height) {
                if (first < 0) { first = i; nearFrom = i }
                nearTo = i
                if (!pinch.isInProgress) request(i)
                val dst = RectF(-sx, t, -sx + pw(), t + h)
                cache.get(i)?.let { c.drawBitmap(it.first, null, dst, paint) }
                if (sel != null && i >= sel.first.p && i <= sel.second.p) {
                    val q = quads.getOrPut(i) { boxes(i, sel.first, sel.second) }
                    val s = pw() / sizes[i][0]
                    for (k in 4 until q.size step 4)
                        c.drawRect(dst.left + q[k] * s, t + q[k + 1] * s, dst.left + q[k + 2] * s, t + q[k + 3] * s, hl)
                }
            }
            t += h
        }
        for (p in listOfNotNull(a, b)) { val v = screen(p); c.drawCircle(v.x, v.y + 24, 22f, knob) }
    }

    private fun boxes(i: Int, s: Pt, e: Pt) = Native.select(doc, i, if (i == s.p) s.x else 0f, if (i == s.p) s.y else 0f,
        if (i == e.p) e.x else 1e5f, if (i == e.p) e.y else 1e5f, false)

    private fun screen(p: Pt): PointF {
        val s = pw() / sizes[p.p][0]
        return PointF(p.x * s - sx, top(p.p) - sy + p.y * s)
    }

    private fun ordered(): Pair<Pt, Pt>? {
        val x = a ?: return null; val y = b ?: return null
        return if (x.p < y.p || (x.p == y.p && (x.y < y.y || (x.y == y.y && x.x <= y.x)))) x to y else y to x
    }

    private fun read(d: Long, i: Int, s: Pt, e: Pt) = String(Native.text(d, i,
        if (i == s.p) s.x else 0f, if (i == s.p) s.y else 0f,
        if (i == e.p) e.x else 1e5f, if (i == e.p) e.y else 1e5f))

    /* long selections are read off the UI thread; reading stops once the clipboard limit is reached */
    private fun withSelection(done: (String) -> Unit) {
        val (s, e) = ordered() ?: return
        val d = doc
        if (d == 0L) return
        val from = Pt(s.p, s.x, s.y); val to = Pt(e.p, e.x, e.y)
        worker.execute {
            val out = StringBuilder()
            var i = from.p
            while (i <= to.p && out.length <= Actions.MAX_CLIP) { out.append(read(d, i, from, to)).append('\n'); i++ }
            post { done(out.toString().trim()) }
        }
    }

    fun clearSelection() {
        removeCallbacks(edge)
        a = null; b = null; drag = null; quads.clear()
        bar?.finish(); bar = null
        invalidate()
    }

    private fun showBar() {
        bar = startActionMode(object : ActionMode.Callback2() {
            override fun onCreateActionMode(m: ActionMode, menu: Menu): Boolean { Actions.addTo(menu, true); return true }
            override fun onPrepareActionMode(m: ActionMode, menu: Menu): Boolean {
                val sel = ordered()
                val d = doc
                val short = sel != null && d != 0L && sel.second.p - sel.first.p <= 1
                menu.findItem(Actions.DICT).isVisible = short &&
                    Actions.term((sel!!.first.p..sel.second.p).joinToString("\n") { read(d, it, sel.first, sel.second) }) != null
                return true
            }
            override fun onActionItemClicked(m: ActionMode, i: MenuItem): Boolean {
                val id = i.itemId
                withSelection { Actions.run(act, id, it); clearSelection() }
                return true
            }
            override fun onDestroyActionMode(m: ActionMode) {
                if (bar === m) { bar = null; clearSelection() }
            }
            override fun onGetContentRect(m: ActionMode, v: View?, out: Rect) {
                val sel = ordered() ?: return
                val p = screen(sel.first); val q = screen(sel.second)
                val top = p.y.toInt().coerceIn(0, height)
                out.set(0, top, width, (q.y.toInt() + 60).coerceIn(top, height))
            }
        }, ActionMode.TYPE_FLOATING)
    }

    private val edge: Runnable = object : Runnable {      // auto-scroll while dragging a handle near an edge
        override fun run() {
            val d = drag ?: return
            val step = if (fy > height - 120) 24f else if (fy < 120) -24f else 0f
            if (moved && step != 0f) { sy += step; clamp(); move(d) }
            postDelayed(this, 16)
        }
    }

    private fun move(d: Pt) {
        at(fx, fy - 40)?.let { d.p = it.p; d.x = it.x; d.y = it.y; quads.clear(); invalidate() }
    }

    private fun cancelDetectors(e: MotionEvent) {
        val c = MotionEvent.obtain(e)
        c.action = MotionEvent.ACTION_CANCEL
        tap.onTouchEvent(c); pinch.onTouchEvent(c)
        c.recycle()
    }

    override fun onTouchEvent(e: MotionEvent): Boolean {
        fx = e.x; fy = e.y
        val up = e.actionMasked == MotionEvent.ACTION_UP || e.actionMasked == MotionEvent.ACTION_CANCEL
        if (e.actionMasked == MotionEvent.ACTION_DOWN) {
            downX = e.x; downY = e.y; moved = false; fromLongPress = false
            drag = listOfNotNull(a, b).firstOrNull { val v = screen(it); kotlin.math.hypot(v.x - e.x, v.y + 24 - e.y) < 70 }
            /* a touch on a handle never reaches the detectors, so it cannot scroll or clear */
            if (drag != null) { scroller.forceFinished(true); removeCallbacks(edge); post(edge); return true }
        }
        val d = drag
        if (d != null) {
            /* after a long press the detectors still hold the touch: release them once */
            if (fromLongPress) { cancelDetectors(e); fromLongPress = false; removeCallbacks(edge); post(edge) }
            if (!moved && kotlin.math.hypot(e.x - downX, e.y - downY) > slop) moved = true
            if (moved && e.actionMasked == MotionEvent.ACTION_MOVE) move(d)
            if (up) { drag = null; removeCallbacks(edge); bar?.invalidate(); bar?.invalidateContentRect() }
            return true
        }
        pinch.onTouchEvent(e)
        if (!pinch.isInProgress) tap.onTouchEvent(e)
        if (up) invalidate()
        return true
    }
}
