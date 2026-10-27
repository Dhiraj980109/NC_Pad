package com.ncpad.dashboard

import android.annotation.SuppressLint
import android.app.AlertDialog
import android.content.ActivityNotFoundException
import android.content.ContentValues
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.MediaStore
import android.text.Html
import android.text.InputType
import android.view.View
import android.webkit.JavascriptInterface
import android.webkit.ValueCallback
import android.webkit.WebChromeClient
import android.webkit.WebResourceError
import android.webkit.WebResourceRequest
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.Button
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.ProgressBar
import android.widget.TextView
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.contract.ActivityResultContracts
import androidx.swiperefreshlayout.widget.SwipeRefreshLayout
import java.io.File

/**
 * Shows the NC-Pad Raspberry Pi dashboard full screen. The dashboard itself
 * (pages, controls, safety checks) lives on the Pi; this app only adds the
 * Pi address setting, file picking for firmware upload, log saving and an
 * offline screen.
 */
class MainActivity : ComponentActivity() {

    private lateinit var web: WebView
    private lateinit var refresh: SwipeRefreshLayout
    private lateinit var progress: ProgressBar
    private lateinit var errorView: View
    private lateinit var errorDetail: TextView

    private var fileCallback: ValueCallback<Array<Uri>>? = null

    private val pickFile = registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        val uri = result.data?.data
        fileCallback?.onReceiveValue(if (result.resultCode == RESULT_OK && uri != null) arrayOf(uri) else null)
        fileCallback = null
    }

    private val prefs by lazy { getSharedPreferences("ncpad", Context.MODE_PRIVATE) }
    private var baseUrl: String?
        get() = prefs.getString(KEY_BASE_URL, null)
        set(value) = prefs.edit().putString(KEY_BASE_URL, value).apply()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        web = findViewById(R.id.web)
        refresh = findViewById(R.id.refresh)
        progress = findViewById(R.id.progress)
        errorView = findViewById(R.id.error)
        errorDetail = findViewById(R.id.error_detail)

        setUpWebView()
        refresh.setColorSchemeColors(getColor(R.color.accent))
        refresh.setOnRefreshListener { web.reload() }
        // Pull-to-refresh only from the top of the page, and never on the event
        // log, whose own list scrolls.
        refresh.setOnChildScrollUpCallback { _, _ -> web.scrollY > 0 || web.url?.contains("/logs") == true }

        findViewById<Button>(R.id.retry).setOnClickListener { load() }
        findViewById<Button>(R.id.change_address).setOnClickListener { askForAddress() }

        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                if (errorView.visibility != View.VISIBLE && web.canGoBack()) web.goBack() else finish()
            }
        })

        val restored = savedInstanceState?.let { web.restoreState(it) } != null
        if (!restored) load()
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        web.saveState(outState)
    }

    @SuppressLint("SetJavaScriptEnabled")
    private fun setUpWebView() {
        web.settings.apply {
            javaScriptEnabled = true
            domStorageEnabled = true            // PIN (sessionStorage) and theme (localStorage)
            allowFileAccess = false
            allowContentAccess = true           // firmware file chosen from the picker
            setSupportZoom(false)
            userAgentString = "$userAgentString NCPadAndroid/${BuildConfigCompat.versionName(this@MainActivity)}"
        }
        web.addJavascriptInterface(AppBridge(), "NCPadAndroid")

        web.webViewClient = object : WebViewClient() {
            override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest): Boolean {
                val base = baseUrl?.let(Uri::parse) ?: return false
                val target = request.url
                if (target.host == base.host && target.port == base.port) return false
                // Anything that is not the dashboard opens in the browser.
                try {
                    startActivity(Intent(Intent.ACTION_VIEW, target))
                } catch (_: ActivityNotFoundException) {
                }
                return true
            }

            override fun onPageStarted(view: WebView, url: String?, favicon: Bitmap?) {
                progress.visibility = View.VISIBLE
            }

            override fun onPageFinished(view: WebView, url: String?) {
                progress.visibility = View.GONE
                refresh.isRefreshing = false
            }

            override fun onReceivedError(view: WebView, request: WebResourceRequest, error: WebResourceError) {
                if (request.isForMainFrame) showError(error.description?.toString() ?: "Network error")
            }
        }

        web.webChromeClient = object : WebChromeClient() {
            override fun onProgressChanged(view: WebView, newProgress: Int) {
                progress.progress = newProgress
            }

            override fun onShowFileChooser(
                view: WebView,
                callback: ValueCallback<Array<Uri>>,
                params: FileChooserParams,
            ): Boolean {
                fileCallback?.onReceiveValue(null)
                fileCallback = callback
                // .elf/.bin have no reliable MIME type, so allow any file; the
                // Pi checks the image before anything is written.
                val intent = Intent(Intent.ACTION_OPEN_DOCUMENT)
                    .addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("*/*")
                return try {
                    pickFile.launch(intent)
                    true
                } catch (_: ActivityNotFoundException) {
                    fileCallback = null
                    Toast.makeText(this@MainActivity, R.string.no_file_picker, Toast.LENGTH_LONG).show()
                    false
                }
            }
        }
    }

    private fun load() {
        val url = baseUrl ?: return askForAddress(firstRun = true)
        errorView.visibility = View.GONE
        refresh.visibility = View.VISIBLE
        web.loadUrl(url)
    }

    private fun showError(reason: String) {
        progress.visibility = View.GONE
        refresh.isRefreshing = false
        refresh.visibility = View.GONE
        errorDetail.text = getString(R.string.error_detail, baseUrl ?: "", reason)
        errorView.visibility = View.VISIBLE
    }

    private fun askForAddress(firstRun: Boolean = false) {
        val input = EditText(this).apply {
            hint = getString(R.string.address_hint)
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_URI
            setSingleLine()
            baseUrl?.let { setText(it.removePrefix("http://").removeSuffix("/")) }
        }
        val pad = (20 * resources.displayMetrics.density).toInt()
        val container = FrameLayout(this).apply {
            setPadding(pad, pad / 2, pad, 0)
            addView(input)
        }
        val dialog = AlertDialog.Builder(this)
            .setTitle(R.string.address_title)
            .setMessage(Html.fromHtml(getString(R.string.address_message), Html.FROM_HTML_MODE_LEGACY))
            .setView(container)
            .setPositiveButton(R.string.connect, null)
            .setNegativeButton(R.string.cancel) { _, _ -> if (firstRun) finish() }
            .setCancelable(!firstRun)
            .create()
        dialog.setOnShowListener {
            dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener {
                val url = normalizeAddress(input.text.toString())
                if (url == null) {
                    input.error = getString(R.string.address_invalid)
                } else {
                    baseUrl = url
                    dialog.dismiss()
                    web.clearHistory()
                    load()
                }
            }
        }
        dialog.show()
    }

    /** Called from the dashboard page (window.NCPadAndroid). */
    private inner class AppBridge {
        @JavascriptInterface
        fun changeAddress() = runOnUiThread { askForAddress() }

        @JavascriptInterface
        fun saveText(fileName: String, text: String) {
            val name = fileName.replace(Regex("[^A-Za-z0-9._-]"), "_").ifBlank { "ncpad.txt" }
            val message = try {
                getString(R.string.saved_to, saveToDownloads(name, text.toByteArray()))
            } catch (e: Exception) {
                getString(R.string.save_failed, e.message ?: e.javaClass.simpleName)
            }
            runOnUiThread { Toast.makeText(this@MainActivity, message, Toast.LENGTH_LONG).show() }
        }
    }

    /** Saves to the public Downloads folder (Android 10+) or app storage. */
    private fun saveToDownloads(name: String, bytes: ByteArray): String {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val values = ContentValues().apply {
                put(MediaStore.Downloads.DISPLAY_NAME, name)
                put(MediaStore.Downloads.MIME_TYPE, "text/plain")
            }
            val uri = contentResolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values)
                ?: error("Downloads is not available")
            contentResolver.openOutputStream(uri)?.use { it.write(bytes) } ?: error("cannot open file")
            return "Downloads/$name"
        }
        val dir = getExternalFilesDir(Environment.DIRECTORY_DOWNLOADS) ?: filesDir
        val file = File(dir, name)
        file.writeBytes(bytes)
        return file.absolutePath
    }

    companion object {
        private const val KEY_BASE_URL = "base_url"
        private const val DEFAULT_PORT = 8080

        /** "ncpad.local", "192.168.1.20:8080" or a full http URL -> "http://host:port/". */
        fun normalizeAddress(raw: String): String? {
            var text = raw.trim()
            if (text.isEmpty()) return null
            if (!text.contains("://")) text = "http://$text"
            val uri = Uri.parse(text)
            val host = uri.host ?: return null
            if (uri.scheme != "http" && uri.scheme != "https") return null
            if (!host.matches(Regex("[A-Za-z0-9.-]+|\\[[0-9A-Fa-f:]+]"))) return null
            val port = if (uri.port > 0) uri.port else DEFAULT_PORT
            return "${uri.scheme}://$host:$port/"
        }
    }
}

/** Version name without enabling BuildConfig generation. */
private object BuildConfigCompat {
    fun versionName(context: Context): String = try {
        context.packageManager.getPackageInfo(context.packageName, 0).versionName ?: "?"
    } catch (_: Exception) {
        "?"
    }
}
