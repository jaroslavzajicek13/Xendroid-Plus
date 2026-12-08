package xendroid.compose.ui.design

import android.os.Build
import android.view.KeyEvent
import android.view.Window
import android.view.WindowManager
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.collectIsPressedAsState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.WindowInsetsSides
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.only
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Icon
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.focus.focusProperties
import androidx.compose.ui.focus.onFocusChanged
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.compose.ui.window.DialogWindowProvider
import kotlinx.coroutines.delay
import xendroid.compose.R
import xendroid.compose.gamepad.MenuButtons

/**
 * The app's modal sheet: from the bottom in portrait, centred in landscape, on a dark scrim.
 * [title] and [subtitle] head it; [actions] (buttons, right-aligned) close it.
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun XdSheet(
    onDismiss: () -> Unit,
    title: String?,
    modifier: Modifier = Modifier,
    subtitle: String? = null,
    wide: Boolean = false,
    dismissible: Boolean = true,
    closeButton: Boolean = true,
    actions: (@Composable RowScope.() -> Unit)? = null,
    swapConfirmInput: Boolean = true,
    content: @Composable ColumnScope.() -> Unit,
) {
    Dialog(
        onDismissRequest = { if (dismissible) onDismiss() },
        properties = DialogProperties(
            usePlatformDefaultWidth = false, decorFitsSystemWindows = false,
            dismissOnBackPress = dismissible, dismissOnClickOutside = dismissible,
        ),
    ) {
        (LocalView.current.parent as? DialogWindowProvider)?.window?.setDimAmount(0f)
        XdDialogEdgeToEdge(swapConfirmInput = swapConfirmInput)
        val c = Xd.colors
        // Round 2: with a controller the sheet's first control has the focus as it opens, so A
        // works at once (nothing had it, and the first press only woke the focus up). A sheet
        // that gives the focus itself (the key capture) keeps it.
        val focus = androidx.compose.ui.platform.LocalFocusManager.current
        val inside = androidx.compose.runtime.remember { java.util.concurrent.atomic.AtomicBoolean(false) }
        if (c.controller) androidx.compose.runtime.LaunchedEffect(Unit) {
            androidx.compose.runtime.withFrameNanos { }
            androidx.compose.runtime.withFrameNanos { }
            if (!inside.get()) focus.moveFocus(androidx.compose.ui.focus.FocusDirection.Next)
        }
        BoxWithConstraints(
            Modifier.fillMaxSize().background(c.scrim).tapOnly { if (dismissible) onDismiss() },
        ) {
            val landscape = maxWidth > maxHeight
            val maxW = if (wide) 660.dp else 560.dp
            val shape = if (landscape) RoundedCornerShape(20.dp) else RoundedCornerShape(topStart = 22.dp, topEnd = 22.dp)
            val scroll = rememberScrollState()
            Column(
                modifier
                    .align(if (landscape) Alignment.Center else Alignment.BottomCenter)
                    .then(
                        if (landscape) {
                            Modifier.windowInsetsPadding(WindowInsets.safeDrawing).padding(horizontal = 24.dp, vertical = 12.dp)
                        } else {
                            Modifier.windowInsetsPadding(WindowInsets.safeDrawing.only(WindowInsetsSides.Top + WindowInsetsSides.Horizontal))
                        }
                    )
                    .widthIn(max = maxW)
                    .fillMaxWidth()
                    .heightIn(max = maxHeight * if (landscape) 0.92f else 0.9f)
                    .clip(shape)
                    .background(c.solid(c.sheet))
                    .border(1.dp, c.panelBorder, shape)
                    .tapOnly {}
                    .onFocusChanged { inside.set(it.hasFocus) }
                    // By touch nothing takes the focus as the sheet opens (the screen is in touch
                    // mode, where Android gives no first focus), so no text field raises the
                    // keyboard; a controller, out of touch mode, can always move in.
                    .then(if (landscape) Modifier else Modifier.navigationBarsPadding())
                    .imePadding()
                    .verticalScrollFade(scroll)
                    .verticalScroll(scroll)
                    .padding(start = 20.dp, end = 20.dp, top = if (!landscape && dismissible) 10.dp else 16.dp, bottom = 20.dp),
                verticalArrangement = Arrangement.spacedBy(14.dp),
            ) {
                if (!landscape && dismissible) {
                    Box(
                        Modifier
                            .align(Alignment.CenterHorizontally)
                            .width(36.dp)
                            .height(4.dp)
                            .clip(RoundedCornerShape(50))
                            .background(c.line2)
                    )
                }
                if (title != null) {
                    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                        Text(title, style = XdText.sheetTitle, color = c.fg, modifier = Modifier.weight(1f))
                        // With a controller, B closes: the X would only be the first stop of the focus
                        // (nearest the top, it took a controller's first press in the touch layout too).
                        if (closeButton && dismissible && !c.controller) {
                            XdIconButton(
                                XdIcons.x,
                                stringResource(R.string.xd_close),
                                onDismiss,
                                Modifier.focusProperties { canFocus = false },
                            )
                        }
                    }
                    if (subtitle != null) Text(subtitle, style = XdText.note, color = c.fg3, modifier = Modifier.padding(top = 0.dp))
                }
                content()
                if (actions != null) {
                    FlowRow(
                        Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(8.dp, Alignment.End),
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) { actions() }
                }
            }
        }
    }
}

/**
 * Lets the window of a full-size dialog cover the system bars, as the app's own window does (edge
 * to edge); the content then keeps clear of them with the insets. Needed on Android 15+: there the
 * screen size a full-width dialog is measured against (Configuration.screenHeightDp, Compose 1.7)
 * counts the system bars, while a dialog window still fits inside them by default, so the window
 * starts under the status bar and its bottom (a sheet's or the assistant's buttons) falls off the
 * screen. Call it first thing inside the Dialog's content.
 */
@Composable
fun XdDialogEdgeToEdge(swapConfirmInput: Boolean = true) {
    val window = (LocalView.current.parent as? DialogWindowProvider)?.window ?: return
    SideEffect {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.VANILLA_ICE_CREAM) {
            val attrs = window.attributes
            val cutout = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
            if (attrs.fitInsetsTypes != 0 || attrs.layoutInDisplayCutoutMode != cutout) {
                attrs.fitInsetsTypes = 0
                attrs.layoutInDisplayCutoutMode = cutout
                window.attributes = attrs
            }
        }
    }
    val swap = LocalSwapConfirm.current
    DisposableEffect(window, swap, swapConfirmInput) {
        if (!swap || !swapConfirmInput) return@DisposableEffect onDispose {}
        val original = window.callback ?: return@DisposableEffect onDispose {}
        val wrapped = object : Window.Callback by original {
            override fun dispatchKeyEvent(event: KeyEvent): Boolean {
                val code = MenuButtons.dialogSwapKey(event.keyCode, swapConfirm = true)
                    ?: return original.dispatchKeyEvent(event)
                val translated = KeyEvent(
                    event.downTime, event.eventTime, event.action, code, event.repeatCount,
                    event.metaState, event.deviceId, event.scanCode, event.flags, event.source,
                )
                return original.dispatchKeyEvent(translated)
            }
        }
        window.callback = wrapped
        onDispose {
            if (window.callback === wrapped) window.callback = original
        }
    }
}

/**
 * A tap target and nothing more (a scrim, which closes what is over it, and a panel's body, which
 * keeps taps from the scrim): never a stop of the focus. As clickables they were one, invisible,
 * around the controls: a controller's first press landed there, A on the scrim closed the sheet,
 * and B only moved the focus out to them before it closed anything.
 */
internal fun Modifier.tapOnly(onClick: () -> Unit): Modifier =
    this.focusProperties { canFocus = false }.clickable(interactionSource = null, indication = null, onClick = onClick)

/** A choice inside a sheet: title, explanation, control at the end (or stacked below on narrow screens). */
@Composable
fun XdSheetOption(
    title: String,
    modifier: Modifier = Modifier,
    subtitle: String? = null,
    stack: Boolean = false,
    control: (@Composable () -> Unit)? = null,
) {
    val c = Xd.colors
    val shape = RoundedCornerShape(12.dp)
    if (stack && control != null) {
        Column(
            modifier.fillMaxWidth().clip(shape).background(c.s1).border(1.dp, c.line, shape)
                .padding(horizontal = 12.dp, vertical = 10.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Text(title, style = XdText.label, color = c.fg)
                if (subtitle != null) Text(subtitle, style = XdText.small, color = c.fg3)
            }
            control()
        }
    } else {
        Row(
            modifier.fillMaxWidth().clip(shape).background(c.s1).border(1.dp, c.line, shape)
                .padding(horizontal = 12.dp, vertical = 10.dp),
            verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(14.dp),
        ) {
            Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Text(title, style = XdText.label, color = c.fg)
                if (subtitle != null) Text(subtitle, style = XdText.small, color = c.fg3)
            }
            control?.invoke()
        }
    }
}

/** A menu line inside a sheet: icon, text and an optional explanation under it. */
@Composable
fun XdMenuItem(
    text: String,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    icon: ImageVector? = null,
    subtitle: String? = null,
    enabled: Boolean = true,
    tint: Color? = null,
) {
    val c = Xd.colors
    val source = remember { MutableInteractionSource() }
    val pressed by source.collectIsPressedAsState()
    val shape = RoundedCornerShape(12.dp)
    Row(
        modifier
            .fillMaxWidth()
            .heightIn(min = XdSize.touchMin)
            .focusRing(shape)
            .clip(shape)
            .background(if (pressed) c.s2 else Color.Transparent)
            .clickable(interactionSource = source, indication = null, enabled = enabled, role = Role.Button, onClick = onClick)
            .padding(horizontal = 12.dp, vertical = 11.dp),
        verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        if (icon != null) Icon(icon, null, Modifier.size(19.dp), tint = tint ?: if (enabled) c.fg2 else c.fg3)
        Column(Modifier.weight(1f)) {
            Text(text, style = XdText.label, color = tint ?: if (enabled) c.fg else c.fg3, maxLines = 2, overflow = TextOverflow.Ellipsis)
            if (subtitle != null) Text(
                subtitle,
                style = XdText.small.copy(fontWeight = androidx.compose.ui.text.font.FontWeight.Medium),
                color = c.fg3,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
        }
    }
}

/** A short message at the bottom of the screen, optionally with "Desfazer". */
@Stable
class XdToastState {
    data class Toast(val message: String, val action: String?, val onAction: (() -> Unit)?, val id: Long)

    var current by mutableStateOf<Toast?>(null)
        private set
    private var next = 0L

    fun show(message: String, action: String? = null, onAction: (() -> Unit)? = null) {
        current = Toast(message, action, onAction, ++next)
    }

    fun dismiss() { current = null }
}

val LocalXdToast = staticCompositionLocalOf { XdToastState() }

/** Draws [state]'s toast at the bottom centre of the box it is placed in. */
@Composable
fun XdToastHost(state: XdToastState, modifier: Modifier = Modifier) {
    val toast = state.current
    LaunchedEffect(toast?.id) {
        if (toast != null) {
            delay(if (toast.action != null) 5200 else 2800)
            if (state.current?.id == toast.id) state.dismiss()
        }
    }
    val c = Xd.colors
    val reduced = rememberReducedMotion()
    val enter = if (reduced) fadeIn(tween(XdMotion.FAST_MS)) else fadeIn(tween(XdMotion.FAST_MS)) + slideInVertically(tween(XdMotion.NORMAL_MS)) { it / 3 }
    val exit = if (reduced) fadeOut(tween(XdMotion.FAST_MS)) else fadeOut(tween(XdMotion.EXIT_MS)) + slideOutVertically(tween(XdMotion.EXIT_MS)) { it / 3 }
    Box(
        modifier
            .fillMaxWidth()
            .navigationBarsPadding()
            .imePadding()
            .padding(bottom = if (c.controller) 52.dp else 16.dp),
        contentAlignment = Alignment.BottomCenter,
    ) {
        AnimatedVisibility(toast != null, enter = enter, exit = exit) {
            val t = toast ?: return@AnimatedVisibility
            Row(
                Modifier
                    .padding(horizontal = 16.dp)
                    .clip(RoundedCornerShape(12.dp))
                    .background(c.toastBg)
                    .border(1.dp, c.panelBorder, RoundedCornerShape(12.dp))
                    .semantics { liveRegion = LiveRegionMode.Polite }
                    .padding(start = 16.dp, end = 12.dp, top = 10.dp, bottom = 10.dp),
                verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                Text(t.message, style = XdText.bodySm, color = c.toastFg, maxLines = 3, overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f, fill = false))
                if (t.action != null) Text(
                    t.action, style = XdText.labelSm.copy(fontWeight = androidx.compose.ui.text.font.FontWeight.Bold), color = c.acc,
                    modifier = Modifier.clip(RoundedCornerShape(6.dp)).clickable(role = Role.Button) { t.onAction?.invoke(); state.dismiss() }
                        .padding(horizontal = 8.dp, vertical = 6.dp),
                )
            }
        }
    }
}
