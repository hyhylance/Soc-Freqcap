package com.mess1on.socfreqcap

import android.annotation.SuppressLint
import android.content.Context
import android.content.Intent
import android.graphics.Color as AndroidColor
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.view.View
import android.view.WindowInsetsController
import android.view.WindowManager
import android.webkit.ConsoleMessage
import android.webkit.WebChromeClient
import android.webkit.WebView
import androidx.activity.ComponentActivity
import androidx.activity.addCallback
import androidx.activity.compose.setContent
import androidx.compose.foundation.background
import androidx.compose.ui.geometry.Offset
import androidx.compose.foundation.layout.size
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Size
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.windowInsetsTopHeight
import androidx.compose.foundation.layout.statusBars
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.shadow
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.viewinterop.AndroidView
import androidx.lifecycle.lifecycleScope
import com.kyant.backdrop.Backdrop
import com.kyant.backdrop.backdrops.layerBackdrop
import com.kyant.backdrop.backdrops.rememberLayerBackdrop
import com.kyant.backdrop.drawBackdrop
import com.kyant.backdrop.effects.blur
import com.kyant.backdrop.effects.lens
import com.kyant.backdrop.effects.vibrancy
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/* ── 界面状态 ─────────────────────────────────────────────── */

enum class Level { OK, WARN, ERR, MUTED }

data class DialogButton(
    val label: String,
    val primary: Boolean = false,
    val danger: Boolean = false,
    val action: (() -> Unit)? = null
)

data class DialogSpec(
    val title: String,
    val message: String,
    val buttons: List<DialogButton> = listOf(DialogButton("关闭", primary = true))
)

data class MenuEntry(
    val glyph: String,
    val label: String,
    val action: () -> Unit
)

data class UiState(
    val overlay: Boolean = true,
    val title: String = "正在准备",
    val message: String = "检查 root 权限…",
    val loading: Boolean = true,
    val button: String? = null,
    val status: String = "启动中…",
    val level: Level = Level.WARN,
    val sheet: Boolean = false,
    val dialog: DialogSpec? = null
)

sealed interface Action {
    data object Reload : Action
    data object OpenMenu : Action
    data object CloseMenu : Action
    data object Restart : Action
    data object Logs : Action
    data object GameWatch : Action
    data object About : Action
    data object Retry : Action
    data object AccountOnly : Action
}

/**
 * 原生外壳：Compose + miuix + Liquid Glass。
 *
 * 界面分两层：
 *  - 顶栏与浮层（遮罩 / 菜单 / 对话框）用 Compose，玻璃材质走 backdrop；
 *  - 功能页仍然是模块的 index.html（WebView），6000 行界面与 8 套 UI 测试继续有效。
 */
class MainActivity : ComponentActivity() {

    private var web: WebView? = null
    private var pageLoad = 0
    private var connecting = false
    @Volatile
    private var connectedRoot: String? = null

    private var ui by mutableStateOf(UiState())
    private var dark by mutableStateOf(false)
    private var selectedTab by mutableStateOf("home")

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        edgeToEdge()
        createWebView()
        setContent {
            AppScreen(
                state = ui,
                dark = dark,
                webView = web,
                selectedTab = selectedTab,
                onSelectTab = { tab ->
                    web?.evaluateJavascript("window.__sfTab && window.__sfTab('$tab')", null)
                },
                onAction = ::handle,
                onDismissDialog = ::dismissDialog
            )
        }
        onBackPressedDispatcher.addCallback(this) { closeOrNavigateBack() }
        bootstrap()
    }

    /* ── 窗口 ─────────────────────────────────────────────── */

    private fun edgeToEdge() {
        window.statusBarColor = AndroidColor.TRANSPARENT
        window.navigationBarColor = AndroidColor.TRANSPARENT
        if (Build.VERSION.SDK_INT >= 30) {
            window.setDecorFitsSystemWindows(false)
        } else {
            @Suppress("DEPRECATION")
            window.decorView.systemUiVisibility =
                View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                    View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
        }
        if (Build.VERSION.SDK_INT >= 28) {
            window.attributes.layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        }
    }

    fun fromWebDark(isDark: Boolean) {
        runOnUiThread {
            dark = isDark
            val c = if (Build.VERSION.SDK_INT >= 30) window.insetsController else null
            if (c != null) {
                val mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS or
                    WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS
                c.setSystemBarsAppearance(if (isDark) 0 else mask, mask)
            } else {
                @Suppress("DEPRECATION")
                var vis = window.decorView.systemUiVisibility
                vis = if (isDark) vis and View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR.inv()
                else vis or View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR
                @Suppress("DEPRECATION")
                window.decorView.systemUiVisibility = vis
            }
        }
    }

    fun moduleRoot(): String = connectedRoot.orEmpty()
    private var connectedApi: String? = null
    fun moduleApi(): String = connectedApi.orEmpty()

    fun fromWebTab(tab: String) {
        if (tab in setOf("home", "tune", "apps", "me")) runOnUiThread { selectedTab = tab }
    }

    fun fromWebStatus(label: String, kind: String) {
        if (connectedRoot == null) return
        runOnUiThread {
            if (!ui.overlay && connectedRoot != null) {
                val level = when (kind) {
                    "bad" -> Level.ERR
                    "off" -> Level.MUTED
                    "warn" -> Level.WARN
                    else -> Level.OK
                }
                if (ui.status != label || ui.level != level) {
                    ui = ui.copy(status = label, level = level)
                }
            }
        }
    }

    private fun dismissDialog() { ui = ui.copy(dialog = null) }

    /* ── WebView ──────────────────────────────────────────── */

    @SuppressLint("SetJavaScriptEnabled")
    private fun createWebView() {
        val w = WebView(this)
        w.settings.apply {
            javaScriptEnabled = true
            domStorageEnabled = true
            allowFileAccess = false
            allowContentAccess = false
            // AssetClient serves the APK resources and rejects other network URLs; SocCloud is separate.
            setSupportZoom(false)
            builtInZoomControls = false
            setSupportMultipleWindows(false)
            textZoom = 100
        }
        w.setBackgroundColor(AndroidColor.parseColor("#F7F7F9"))
        w.webViewClient = AssetClient(this)
        w.webChromeClient = object : WebChromeClient() {
            override fun onConsoleMessage(m: ConsoleMessage): Boolean {
                android.util.Log.i("SocWebUI", m.message() + " @" + m.lineNumber())
                return true
            }
        }
        w.addJavascriptInterface(Bridge(w, this), "SOC_APP_NATIVE")
        web = w
    }

    /* ── 动作分发 ─────────────────────────────────────────── */

    private fun handle(a: Action) {
        when (a) {
            Action.Reload -> {
                val w = web
                if (w == null || connectedRoot == null) bootstrap()
                else w.evaluateJavascript("window.__sfAction && window.__sfAction('refresh')") {
                    if (!isDestroyed && it != "true") bootstrap()
                }
            }
            Action.OpenMenu -> ui = ui.copy(sheet = true)
            Action.CloseMenu -> ui = ui.copy(sheet = false)
            Action.Restart -> openWebAction("restart")
            Action.Logs -> openWebAction("logs")
            Action.GameWatch -> { ui = ui.copy(sheet = false); if (!BuildConfig.SOC_PREVIEW) actGameWatch() }
            Action.About -> { ui = ui.copy(sheet = false); actAbout() }
            Action.Retry -> bootstrap()
            Action.AccountOnly -> {
                connectedRoot = null
                ui = ui.copy(overlay = false, loading = false, status = "未连接模块 · 仅浏览", level = Level.WARN)
                web?.loadUrl(AssetClient.HOME + "?open=" + (++pageLoad) + "&tab=me")
            }
        }
    }

    /* ── 启动流程 ─────────────────────────────────────────── */

    private fun bootstrap() {
        if (connecting) return
        connecting = true
        connectedRoot = null
        connectedApi = null
        ui = ui.copy(
            overlay = true, loading = true, button = null, sheet = false,
            title = "正在准备", message = "检查 root 与已安装模块…",
            level = Level.WARN, status = "检查模块…"
        )
        lifecycleScope.launch {
            val connection = withContext(Dispatchers.IO) { ModuleBackend.connect() }
            connecting = false
            if (connection.error != null) {
                ui = ui.copy(
                    loading = false, title = connection.issue ?: "无法连接 root",
                    message = if (connection.issue != null) connection.error else
                        "请在管理器的超级用户列表检查「Soc智能限频」的 root 授权。\n\n" + connection.error,
                    button = "重新检查", level = Level.ERR,
                    status = connection.issue ?: "无法连接 root"
                )
                return@launch
            }
            connectedApi = connection.apiPath
            connectedRoot = connection.module
            selectedTab = "home"
            ui = if (connection.module == null) {
                ui.copy(overlay = false, loading = false, status = "演示模式 · 未检测到已安装模块", level = Level.WARN)
            } else {
                ui.copy(overlay = false, loading = false, status = "读取模块状态…", level = Level.WARN)
            }
            web?.loadUrl(AssetClient.HOME + "?open=" + (++pageLoad))
            if (connection.module != null && !BuildConfig.SOC_PREVIEW) maybeAskAccOnce()
        }
    }

    private fun maybeAskAccOnce() {
        val sp = getSharedPreferences("app", Context.MODE_PRIVATE)
        if (sp.getBoolean("acc_prompted", false) || GameWatchService.enabled(this)) return
        sp.edit().putBoolean("acc_prompted", true).apply()
        web?.postDelayed({ if (!isDestroyed && !ui.overlay && !ui.sheet && ui.dialog == null) actGameWatch() }, 1200)
    }

    private fun openWebAction(action: String) {
        ui = ui.copy(sheet = false)
        web?.evaluateJavascript("window.__sfAction && window.__sfAction('$action')", null)
    }

    private fun actAbout() {
        ui = ui.copy(dialog = DialogSpec(
            "关于",
            "App 版本 ${BuildConfig.VERSION_NAME} (${BuildConfig.VERSION_CODE})\n\n" +
                "模块：${connectedRoot ?: "未检测到"}\n\n" +
                "App 和 WebUI 共用模块后端。安装、停用与卸载模块由管理器负责。"
        ))
    }

    private fun actGameWatch() {
        val on = GameWatchService.enabled(this)
        val last = GameWatchService.lastPkg(this)
        val b = StringBuilder()
        b.append("当前：").append(if (on) "已开启" else "未开启").append('\n')
        if (on) b.append("最近识别到：").append(if (last.isEmpty()) "（还没切换过窗口）" else last).append('\n')
        b.append('\n')
            .append("部分系统上，守护自己取到的前台包名是错的（例如一直报 com.android.incallui），")
            .append("结果游戏里也照常限频。开启后由系统把「当前窗口属于哪个应用」告诉本应用，")
            .append("再交给守护判断，不依赖 dumpsys。\n\n")
            .append("只读包名，不读屏幕内容、文字或任何个人信息。\n\n")
            .append("提示（ColorOS / realmeUI / OxygenOS）：若开启后系统仍频繁回收无障碍服务，")
            .append("建议在系统设置中将「Soc智能限频」设为「允许后台高耗电 / 完全允许后台行为」，")
            .append("并在最近任务栏锁定卡片。")
        ui = ui.copy(
            dialog = DialogSpec(
                "游戏识别", b.toString(),
                listOf(
                    DialogButton(
                        if (on) "去系统设置管理" else "去系统设置开启",
                        primary = true
                    ) {
                        try {
                            startActivity(Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS))
                        } catch (ignored: Exception) {
                        }
                    },
                    DialogButton("稍后设置")
                )
            )
        )
    }

    /* ── 生命周期 ─────────────────────────────────────────── */

    private fun closeOrNavigateBack() {
        when {
            ui.dialog != null -> dismissDialog()
            ui.sheet -> ui = ui.copy(sheet = false)
            ui.overlay -> finish()
            else -> {
                val w = web ?: return finish()
                w.evaluateJavascript("Boolean(window.sfBack && window.sfBack())") { handled ->
                    if (handled != "true" && !isDestroyed) finish()
                }
            }
        }
    }

    override fun onDestroy() {
        web?.removeJavascriptInterface("SOC_APP_NATIVE")
        web?.destroy()
        web = null
        super.onDestroy()
    }

}

/* ── Compose 界面 ─────────────────────────────────────────── */

@Composable
private fun AppScreen(
    state: UiState,
    dark: Boolean,
    webView: WebView?,
    selectedTab: String,
    onSelectTab: (String) -> Unit,
    onAction: (Action) -> Unit,
    onDismissDialog: () -> Unit
) {
    val backdrop = rememberLayerBackdrop()
    // Measure the native header including its status-bar inset. The WebView must not scroll under it.
    val density = androidx.compose.ui.platform.LocalDensity.current
    var topBarHeight by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf(86.dp)
    }
    val tabBarSpace = 96.dp
    Box(Modifier.fillMaxSize().background(Miuix.bg(dark).copy(alpha = if (dark) 0.42f else 0.35f))) {
        // 采样层只放静态背景：WebView 每帧变化，放进来会让 layer 每帧重录、玻璃闪烁。
        Box(Modifier.fillMaxSize().layerBackdrop(backdrop)) {
            DecorativeBackground(dark)
        }
        // 内容层不参与采样；上下留出原生顶栏与底栏的位置
        Column(
            Modifier
                .fillMaxSize()
                .padding(top = topBarHeight, bottom = tabBarSpace)
        ) {
            if (webView != null) {
                AndroidView(factory = { webView }, modifier = Modifier.fillMaxSize())
            }
        }
        TopBar(
            state, dark, backdrop, onAction,
            modifier = Modifier.onSizeChanged {
                topBarHeight = with(density) { it.height.toDp() }
            }
        )
        GlassTabBar(
            backdrop = backdrop,
            dark = dark,
            selected = selectedTab,
            onSelect = onSelectTab,
            modifier = Modifier.align(Alignment.BottomCenter)
        )
        if (state.overlay) Overlay(state, dark, backdrop, onAction)
        if (state.sheet) MenuSheet(dark, backdrop, onAction)
        state.dialog?.let { DialogHost(it, dark, backdrop, onDismissDialog) }
    }
}

@Composable
private fun TopBar(
    state: UiState,
    dark: Boolean,
    backdrop: Backdrop,
    onAction: (Action) -> Unit,
    modifier: Modifier = Modifier
) {
    /* lens 只支持 RoundedRectangularShape / CornerBasedShape：
       这里要的是"上方两角圆、下方直角"，用 RoundedCornerShape 的角参数表达。 */
    val barShape = RoundedCornerShape(
        topStart = 20.dp, topEnd = 20.dp,
        bottomStart = 0.dp, bottomEnd = 0.dp
    )
    val statusColor = when (state.level) {
        Level.OK -> Miuix.ok(dark)
        Level.ERR -> Miuix.danger(dark)
        Level.WARN -> Miuix.warn(dark)
        Level.MUTED -> Miuix.text2(dark)
    }
    Column(
        modifier
            .fillMaxWidth()
            .clip(barShape)
            .drawBackdrop(
                backdrop = backdrop,
                shape = { barShape },
                effects = {
                    vibrancy()
                    blur(6.dp.toPx())
                    lens(
                        refractionHeight = 10.dp.toPx(),
                        refractionAmount = 20.dp.toPx()
                    )
                }
            )
            .background(Miuix.bg(dark))
    ) {
        Spacer(Modifier.windowInsetsTopHeight(WindowInsets.statusBars))
        Row(
            Modifier
                .fillMaxWidth()
                .padding(start = 16.dp, end = 10.dp, top = 6.dp, bottom = 8.dp),
            verticalAlignment = Alignment.CenterVertically
        ) {
            /* 头部按旧版排：圆角图标 + 模块名 + 作者行（带版本胶囊）+ 状态小字 */
            Box(
                Modifier
                    .size(38.dp)
                    .clip(RoundedCornerShape(12.dp))
                    .background(Color.White),
                contentAlignment = Alignment.Center
            ) {
                WaveMark(Color(0xFF0066CC), Modifier.size(22.dp))
            }
            Spacer(Modifier.width(10.dp))
            Column(Modifier.weight(1f)) {
                Text(
                    "Soc智能限频",
                    color = Miuix.text(dark),
                    fontSize = 17.sp,
                    fontWeight = FontWeight.Bold
                )
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Text("梦笙Mess1on & Ktwo ·", color = Miuix.text2(dark), fontSize = 11.sp)
                    Spacer(Modifier.width(6.dp))
                    Box(
                        Modifier
                            .clip(RoundedCornerShape(999.dp))
                            .background(Color(0x1A0066CC))
                            .padding(horizontal = 7.dp, vertical = 1.dp)
                    ) {
                        Text(
                            BuildConfig.VERSION_NAME,
                            color = Color(0xFF0066CC),
                            fontSize = 10.sp,
                            fontWeight = FontWeight.SemiBold
                        )
                    }
                }
                Row(verticalAlignment = Alignment.CenterVertically) {
                    StatusDot(statusColor, 6)
                    Spacer(Modifier.width(5.dp))
                    Text(
                        state.status,
                        color = Miuix.text2(dark),
                        fontSize = 10.sp,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis
                    )
                }
            }
            GlassIconButton("↻", dark, backdrop) { onAction(Action.Reload) }
            Spacer(Modifier.width(8.dp))
            GlassIconButton("⋯", dark, backdrop) { onAction(Action.OpenMenu) }
        }
    }
}

@Composable
private fun GlassTabBar(
    backdrop: Backdrop,
    dark: Boolean,
    selected: String,
    onSelect: (String) -> Unit,
    modifier: Modifier = Modifier
) {
    val shape = RoundedCornerShape(28.dp)
    val tabs = listOf(
        "home" to "概览",
        "tune" to "调控",
        "apps" to "应用",
        "me" to "我的"
    )
    Column(
        modifier
            .fillMaxWidth()
            .navigationBarsPadding()
            .padding(horizontal = 12.dp, vertical = 10.dp)
    ) {
        Row(
            Modifier
                .fillMaxWidth()
                .height(64.dp)
                /* 导航贴底、背景又是浅色玻璃，没有阴影就和页面糊在一起。
                   elevation 会向四周扩散，上方能看出 8~10dp 的层次。 */
                .shadow(elevation = 10.dp, shape = shape, clip = false)
                .clip(shape)
                .drawBackdrop(
                    backdrop = backdrop,
                    shape = { shape },
                    effects = {
                        vibrancy()
                        blur(8.dp.toPx())
                        lens(
                            refractionHeight = 14.dp.toPx(),
                            refractionAmount = 28.dp.toPx()
                        )
                    }
                )
                .background(if (dark) Color(0x4D1C1C1E) else Color(0x55FFFFFF))
                .border(1.dp, Miuix.line(dark), shape),
            verticalAlignment = Alignment.CenterVertically
        ) {
            tabs.forEach { t ->
                val on = selected == t.first
                Column(
                    Modifier
                        .weight(1f)
                        .fillMaxHeight()
                        .padding(horizontal = 4.dp, vertical = 6.dp)
                        .clip(RoundedCornerShape(20.dp))
                        .background(
                            if (on) Miuix.accent(dark).copy(alpha = 0.14f)
                            else Color.Transparent
                        )
                        .clickable { onSelect(t.first) },
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.Center
                ) {
                    TabGlyph(
                        kind = t.first,
                        color = if (on) Miuix.accent(dark) else Miuix.text2(dark)
                    )
                    Text(
                        t.second,
                        color = if (on) Miuix.accent(dark) else Miuix.text2(dark),
                        fontSize = 11.sp
                    )
                }
            }
        }
    }
}

@Composable
private fun Overlay(
    state: UiState,
    dark: Boolean,
    backdrop: Backdrop,
    onAction: (Action) -> Unit
) {
    OverlayScrim(dark) {
        GlassPanel(
            backdrop = backdrop,
            dark = dark,
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 26.dp),
            radius = 24,
            alpha = 0.9f,
            contentPadding = 22
        ) {
            Text(
                state.title,
                color = Miuix.text(dark),
                fontSize = 18.sp,
                fontWeight = FontWeight.Bold
            )
            Spacer(Modifier.height(10.dp))
            Text(
                state.message,
                color = Miuix.text2(dark),
                fontSize = 13.sp,
                lineHeight = 20.sp
            )
            if (state.loading) {
                Spacer(Modifier.height(16.dp))
                Box(Modifier.fillMaxWidth(), contentAlignment = Alignment.Center) {
                    TinyProgress(dark)
                }
            }
            val btn = state.button
            if (btn != null) {
                Spacer(Modifier.height(16.dp))
                Box(Modifier.fillMaxWidth(), contentAlignment = Alignment.Center) {
                    MiuixButton(btn, dark, primary = true) { onAction(Action.Retry) }
                }
                Spacer(Modifier.height(8.dp))
                Box(Modifier.fillMaxWidth(), contentAlignment = Alignment.Center) {
                    MiuixButton("仅访问账号", dark, primary = false) { onAction(Action.AccountOnly) }
                }
            }
        }
    }
}

@Composable
private fun MenuSheet(
    dark: Boolean,
    backdrop: Backdrop,
    onAction: (Action) -> Unit
) {
    val entries = listOf(
        MenuEntry("▷", "重启守护") { onAction(Action.Restart) },
        MenuEntry("≡", "查看日志") { onAction(Action.Logs) },
        MenuEntry("◌", "游戏识别") { onAction(Action.GameWatch) },
        MenuEntry("ⓘ", "关于") { onAction(Action.About) }
    )
    Box(
        Modifier
            .fillMaxSize()
            .background(Color(0x66000000))
            .clickable { onAction(Action.CloseMenu) },
        contentAlignment = Alignment.BottomCenter
    ) {
        GlassPanel(
            backdrop = backdrop,
            dark = dark,
            modifier = Modifier.fillMaxWidth(),
            radius = 28,
            alpha = 0.94f,
            contentPadding = 8
        ) {
            Text(
                "更多操作",
                color = Miuix.text2(dark),
                fontSize = 12.sp,
                fontWeight = FontWeight.SemiBold,
                modifier = Modifier.padding(start = 12.dp, top = 6.dp, bottom = 4.dp)
            )
            entries.forEach { e ->
                Row(
                    Modifier
                        .fillMaxWidth()
                        .clickable { e.action() }
                        .padding(horizontal = 12.dp, vertical = 13.dp),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Text(
                        e.glyph,
                        color = Miuix.text2(dark),
                        fontSize = 15.sp
                    )
                    Spacer(Modifier.width(14.dp))
                    Text(
                        e.label,
                        color = Miuix.text(dark),
                        fontSize = 15.sp
                    )
                }
            }
            Spacer(Modifier.height(8.dp))
        }
    }
}

@Composable
private fun DialogHost(spec: DialogSpec, dark: Boolean, backdrop: Backdrop, onDismiss: () -> Unit) {
    Box(
        Modifier
            .fillMaxSize()
            .background(Color(0x66000000)),
        contentAlignment = Alignment.Center
    ) {
        GlassPanel(
            backdrop = backdrop,
            dark = dark,
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 28.dp),
            radius = 24,
            alpha = 0.95f,
            contentPadding = 22
        ) {
            Text(
                spec.title,
                color = Miuix.text(dark),
                fontSize = 17.sp,
                fontWeight = FontWeight.Bold
            )
            Spacer(Modifier.height(10.dp))
            Text(
                spec.message,
                color = Miuix.text2(dark),
                fontSize = 13.sp,
                lineHeight = 20.sp,
                modifier = Modifier
                    .heightIn(max = 420.dp)
                    .verticalScroll(rememberScrollState())
            )
            Spacer(Modifier.height(18.dp))
            Row(
                Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                spec.buttons.forEach { b ->
                    MiuixButton(
                        text = b.label,
                        dark = dark,
                        primary = b.primary,
                        danger = b.danger,
                        modifier = Modifier.weight(1f),
                        onClick = {
                            onDismiss()
                            b.action?.invoke()
                        }
                    )
                }
            }
        }
    }
}


@Composable
private fun TabGlyph(kind: String, color: Color, modifier: Modifier = Modifier) {
    Canvas(modifier.size(22.dp)) {
        val s = size.minDimension
        val sw = s * 0.095f
        val stroke = Stroke(width = sw, cap = StrokeCap.Round, join = StrokeJoin.Round)
        when (kind) {
            "home" -> {
                drawArc(
                    color = color, startAngle = 200f, sweepAngle = 140f, useCenter = false,
                    topLeft = Offset(s * 0.12f, s * 0.18f),
                    size = Size(s * 0.76f, s * 0.76f), style = stroke
                )
                drawLine(
                    color, Offset(s * 0.5f, s * 0.56f), Offset(s * 0.69f, s * 0.28f),
                    strokeWidth = sw, cap = StrokeCap.Round
                )
            }
            "tune" -> {
                drawLine(color, Offset(s * 0.16f, s * 0.3f), Offset(s * 0.84f, s * 0.3f), sw, StrokeCap.Round)
                drawLine(color, Offset(s * 0.16f, s * 0.5f), Offset(s * 0.62f, s * 0.5f), sw, StrokeCap.Round)
                drawLine(color, Offset(s * 0.16f, s * 0.7f), Offset(s * 0.46f, s * 0.7f), sw, StrokeCap.Round)
                drawCircle(color, s * 0.075f, Offset(s * 0.68f, s * 0.3f))
                drawCircle(color, s * 0.075f, Offset(s * 0.38f, s * 0.5f))
                drawCircle(color, s * 0.075f, Offset(s * 0.62f, s * 0.7f))
            }
            "apps" -> {
                val r = s * 0.16f
                listOf(
                    Offset(s * 0.3f, s * 0.3f), Offset(s * 0.7f, s * 0.3f),
                    Offset(s * 0.3f, s * 0.7f), Offset(s * 0.7f, s * 0.7f)
                ).forEach {
                    drawRoundRect(
                        color = color,
                        topLeft = Offset(it.x - r, it.y - r),
                        size = Size(r * 2, r * 2),
                        cornerRadius = CornerRadius(r * 0.55f),
                        style = stroke
                    )
                }
            }
            else -> {
                drawCircle(color, s * 0.15f, Offset(s * 0.5f, s * 0.34f), style = stroke)
                drawArc(
                    color = color, startAngle = 200f, sweepAngle = 140f, useCenter = false,
                    topLeft = Offset(s * 0.2f, s * 0.5f),
                    size = Size(s * 0.6f, s * 0.46f), style = stroke
                )
            }
        }
    }
}


/** 头部那条波形图标：和网页里的 path 同形。 */
@Composable
private fun WaveMark(color: Color, modifier: Modifier = Modifier) {
    androidx.compose.foundation.Canvas(modifier) {
        val w = size.width
        val h = size.height
        val p = androidx.compose.ui.graphics.Path().apply {
            moveTo(w * 0.10f, h * 0.50f)
            lineTo(w * 0.28f, h * 0.50f)
            lineTo(w * 0.40f, h * 0.18f)
            lineTo(w * 0.55f, h * 0.82f)
            lineTo(w * 0.68f, h * 0.50f)
            lineTo(w * 0.90f, h * 0.50f)
        }
        drawPath(
            p, color,
            style = androidx.compose.ui.graphics.drawscope.Stroke(
                width = h * 0.12f,
                cap = androidx.compose.ui.graphics.StrokeCap.Round,
                join = androidx.compose.ui.graphics.StrokeJoin.Round
            )
        )
    }
}
