@file:OptIn(androidx.compose.foundation.ExperimentalFoundationApi::class)

package xendroid.compose.ui.ingame

import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.tween
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.ScrollState
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectHorizontalDragGestures
import androidx.compose.foundation.gestures.detectVerticalDragGestures
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.collectIsPressedAsState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.relocation.BringIntoViewRequester
import androidx.compose.foundation.relocation.bringIntoViewRequester
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Icon
import androidx.compose.material3.Slider
import androidx.compose.material3.SliderDefaults
import androidx.compose.material3.Text
import androidx.compose.material3.VerticalDivider
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.focus.focusProperties
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.compositeOver
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.buildAnnotatedString
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.text.withStyle
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import coil.compose.AsyncImage
import xendroid.compose.R
import xendroid.compose.core.SessionLogs
import xendroid.compose.ui.design.ButtonGlyph
import xendroid.compose.ui.design.CHints
import xendroid.compose.ui.design.LocalSwapConfirm
import xendroid.compose.ui.design.Xd
import xendroid.compose.ui.design.XdButton
import xendroid.compose.ui.design.XdButtonKind
import xendroid.compose.ui.design.XdHint
import xendroid.compose.ui.design.XdIconButton
import xendroid.compose.ui.design.XdIcons
import xendroid.compose.ui.design.XdLayout
import xendroid.compose.ui.design.XdMotion
import xendroid.compose.ui.design.XdRadius
import xendroid.compose.ui.design.XdStepper
import xendroid.compose.ui.design.XdSwitch
import xendroid.compose.ui.design.XdText
import xendroid.compose.ui.design.horizontalScrollFade
import xendroid.compose.ui.design.part
import xendroid.compose.ui.design.rememberReducedMotion
import xendroid.compose.ui.design.verticalScrollFade
import xendroid.compose.ui.panel.GuestPanelOption

/**
 * Round 2: the way into the menu without a button over the game. A strip along the left edge that a
 * drag inward opens; Back (the edge gesture or the button) and the controller's Guide open it too.
 */
@Composable
fun InGameMenuEdge(onOpen: () -> Unit, modifier: Modifier = Modifier) {
    val description = stringResource(R.string.menu_open)
    val rtl = LocalLayoutDirection.current == LayoutDirection.Rtl
    Box(
        modifier.width(24.dp).fillMaxHeight()
            .semantics { contentDescription = description; role = Role.Button }
            .pointerInput(onOpen, rtl) {
                var dragged = 0f
                val threshold = 44.dp.toPx()
                detectHorizontalDragGestures(
                    onDragStart = { dragged = 0f },
                    onHorizontalDrag = { change, amount ->
                        dragged += if (rtl) -amount else amount
                        if (dragged > threshold) {
                            onOpen()
                            dragged = Float.NEGATIVE_INFINITY
                        }
                        change.consume()
                    },
                    onDragEnd = { dragged = 0f },
                    onDragCancel = { dragged = 0f },
                )
            },
    )
}

/** One figure of the menu's status line: "30 FPS", "p99 34 ms", "41 °C"… ([value] in bold). */
data class MenuStat(val value: String, val unit: String? = null, val label: String? = null)

/**
 * What a row of the menu shows. The host builds one per row from its own state (screen tests build
 * them by hand); the row's kind ([InGameAction.kind]) says which fields it reads.
 */
data class MenuValue(
    /** CYCLE and INFO: the value; TOGGLE and BUTTON: a line under the title; SLIDER: the value as read. */
    val text: String? = null,
    /** CHOICE and MULTI: the choices. */
    val options: List<String> = emptyList(),
    /** CHOICE: the chosen one; -1 when none of them is (a value set elsewhere). */
    val selected: Int = -1,
    /** MULTI: the chips that are on. */
    val checked: Set<Int> = emptySet(),
    /** TOGGLE. */
    val on: Boolean = false,
    /** SLIDER: where it sits (0..1), and the stops between the ends (0 = any value). */
    val fraction: Float = 0f,
    val steps: Int = 0,
    val enabled: Boolean = true,
    /** The value is this game's own (its config or its own preference), not the global one. */
    val own: Boolean = false,
    /** A line under the row: why it is off, what it needs, when it applies. */
    val note: String? = null,
)

/** The menu's head, the value of every row, and the session's changes. */
data class InGameMenuModel(
    val values: Map<InGameAction, MenuValue> = emptyMap(),
    val gameName: String? = null,
    val art: Any? = null,
    val paused: Boolean = false,
    val status: List<MenuStat> = emptyList(),
    /** Lines under a category's rows (frame generation notes, phone controllers, the build). */
    val notes: Map<InGamePage, List<String>> = emptyMap(),
    val logSessions: List<SessionLogs.Session> = emptyList(),
    /** Round 2: settings this session changed and kept for the game (the "Kept for…" line). */
    val savedChanges: Int = 0,
    /** Round 2: the HUD as it is set now, drawn at the top of the HUD category (the HUD itself hides under the menu). */
    val hudPreview: HudPreview? = null,
    /** Live system time formatted in the user's locale, shown in the menu header (#146). */
    val clock: String? = null,
)

/** The HUD's settings for the menu's preview: what it shows, how, and its size. */
data class HudPreview(
    val detail: xendroid.compose.core.HudDetail,
    val metrics: Set<xendroid.compose.core.HudMetric>,
    val look: xendroid.compose.core.HudLook,
    val style: xendroid.compose.core.HudStyle,
    val scale: Float,
)

/**
 * Round 2, the in-game menu: a rail of categories (tabs along the top in portrait) and, beside it,
 * the category's options in groups. Each row shows its value and changes it in place: pills for a
 * few choices, a switch, ‹ value › for longer lists, a slider for amounts. A controller moves with
 * ↑↓, changes the row with ←→, acts with A, switches category with LB/RB and closes with B; the host
 * drives that selection ([InGameMenuState]), so the rows only draw it.
 */
@OptIn(ExperimentalFoundationApi::class)
@Composable
fun InGameMenu(
    state: InGameMenuState,
    model: InGameMenuModel,
    onPage: (InGamePage) -> Unit,
    onSelect: (Int) -> Unit,
    /** A, or a tap on the row: flips a switch, takes a cycle's next value, runs a button. */
    onAction: (InGameAction) -> Unit,
    /** ←→, or a tap on ‹ ›: the previous or the next value of a cycle. */
    onAdjust: (InGameAction, Int) -> Unit,
    /** A tap on a pill or a chip: that choice (a chip flips). */
    onChoose: (InGameAction, Int) -> Unit,
    /** A slider dragged to a place (0..1). */
    onSet: (InGameAction, Float) -> Unit,
    onLogChoice: (Int) -> Unit,
    onQuitChoice: (Boolean) -> Unit,
    modifier: Modifier = Modifier,
    /** A slider let go: what it changed is kept (the volume, for the game). */
    onSetDone: (InGameAction) -> Unit = {},
    /** Tap on the backdrop scrim or swipe on the drawer chrome: steps back or closes the menu. */
    onDismiss: () -> Unit = { onAction(InGameAction.RESUME) },
    /** Draws the accent focus frame on the selected row (controller mode or active hardware nav). */
    highlightSelection: Boolean = Xd.controller,
) {
    val c = Xd.colors
    val controller = Xd.controller
    val reduced = rememberReducedMotion()
    val reveal = remember { Animatable(if (reduced) 1f else 0f) }
    LaunchedEffect(reduced) {
        if (reduced) reveal.snapTo(1f)
        else reveal.animateTo(1f, tween(XdMotion.NORMAL_MS))
    }
    val rtl = LocalLayoutDirection.current == LayoutDirection.Rtl
    val density = LocalDensity.current
    var dragDismissPx by remember { mutableFloatStateOf(0f) }
    LaunchedEffect(state.open) { if (state.open) dragDismissPx = 0f }
    val scrimInteraction = remember { MutableInteractionSource() }
    val panelInteraction = remember { MutableInteractionSource() }
    BoxWithConstraints(
        modifier
            .fillMaxSize()
            .background(c.scrim.copy(alpha = c.scrim.alpha * reveal.value))
            .focusProperties { canFocus = false }
            .clickable(interactionSource = scrimInteraction, indication = null, onClick = onDismiss),
    ) {
        val portrait = maxHeight > maxWidth
        val short = maxHeight < 400.dp
        // Show the telemetry strip on standard landscape phones (~390-430 dp tall), hiding only on very short split-screen heights.
        val showStatus = maxHeight >= 350.dp
        // Hardware navigation changes the selected row, not Compose focus: the row is scrolled
        // into view instead of leaving the highlight off-screen.
        val scrollState = remember(state.page, state.confirmingQuit, state.logPicker) { ScrollState(0) }
        val selectedRow = remember(state.page, state.confirmingQuit, state.logPicker) { BringIntoViewRequester() }
        LaunchedEffect(state.page, state.selected, state.confirmingQuit, state.logPicker) {
            // After this frame's layout: when the menu opens, the selected row is not placed yet.
            withFrameNanos { }
            selectedRow.bringIntoView()
        }
        val drawerWidth = XdLayout.inGameDrawerWidthDp(maxWidth.value, controller).dp
        val slideRangePx = with(density) { (if (portrait) 140.dp else drawerWidth).toPx() }
        val dismissThresholdPx = with(density) { 68.dp.toPx() }
        val shape = if (portrait) RoundedCornerShape(topStart = 22.dp, topEnd = 22.dp) else RoundedCornerShape(topEnd = 22.dp, bottomEnd = 22.dp)
        val panel = if (portrait) Modifier.align(Alignment.BottomCenter).fillMaxWidth().fillMaxHeight(0.86f)
        else Modifier.align(Alignment.CenterStart).width(drawerWidth).fillMaxHeight()
        val dialog = state.confirmingQuit || state.logPicker
        val chromeSwipe = if (portrait) {
            Modifier.pointerInput(onDismiss, dialog) {
                detectVerticalDragGestures(
                    onDragEnd = {
                        val closed = dragDismissPx > dismissThresholdPx
                        if (!closed || dialog) dragDismissPx = 0f
                        if (closed) onDismiss()
                    },
                    onDragCancel = { dragDismissPx = 0f },
                ) { _, dragAmount ->
                    dragDismissPx = (dragDismissPx + dragAmount).coerceAtLeast(0f)
                }
            }
        } else {
            Modifier.pointerInput(onDismiss, rtl, dialog) {
                detectHorizontalDragGestures(
                    onDragEnd = {
                        val closed = if (rtl) dragDismissPx > dismissThresholdPx else dragDismissPx < -dismissThresholdPx
                        if (!closed || dialog) dragDismissPx = 0f
                        if (closed) onDismiss()
                    },
                    onDragCancel = { dragDismissPx = 0f },
                ) { _, dragAmount ->
                    dragDismissPx = if (rtl) (dragDismissPx + dragAmount).coerceAtLeast(0f) else (dragDismissPx + dragAmount).coerceAtMost(0f)
                }
            }
        }
        Column(
            panel
                .graphicsLayer {
                    val slide = (1f - reveal.value) * slideRangePx
                    if (portrait) {
                        translationY = slide + dragDismissPx.coerceAtLeast(0f)
                    } else {
                        translationX = if (rtl) slide + dragDismissPx.coerceAtLeast(0f) else -slide + dragDismissPx.coerceAtMost(0f)
                    }
                }
                .clip(shape)
                .background(c.solid(c.sheet))
                .border(1.dp, c.panelBorder, shape)
                .focusProperties { canFocus = false }
                .clickable(interactionSource = panelInteraction, indication = null, onClick = {})
                .windowInsetsPadding(WindowInsets.safeDrawing.part(top = !portrait, bottom = true, start = true, end = portrait))
                .padding(horizontal = if (short) 12.dp else 16.dp, vertical = if (short) 10.dp else 14.dp),
            verticalArrangement = Arrangement.spacedBy(if (short) 8.dp else 10.dp),
        ) {
            if (portrait) {
                val handleDesc = stringResource(R.string.xd_menu_drag_handle)
                Box(
                    Modifier
                        .fillMaxWidth()
                        .then(chromeSwipe)
                        .semantics { contentDescription = handleDesc }
                        .padding(bottom = 2.dp),
                    contentAlignment = Alignment.Center,
                ) {
                    Box(Modifier.width(38.dp).height(4.dp).clip(RoundedCornerShape(50)).background(c.line2))
                }
            }
            // Landscape keeps the height for the rows: leaving and the kept changes sit in the head, no footer.
            Head(
                model = model,
                controller = controller,
                compactActions = !portrait && !dialog,
                onClose = onDismiss,
                onQuit = { onAction(InGameAction.QUIT) },
                onChanges = { onPage(InGamePage.SESSION) },
                modifier = chromeSwipe,
            )
            if (model.status.isNotEmpty() && !dialog && showStatus) StatusLine(model.status)
            val body = Modifier.weight(1f).fillMaxWidth()
            when {
                dialog -> Column(body.verticalScrollFade(scrollState).verticalScroll(scrollState), verticalArrangement = Arrangement.spacedBy(7.dp)) {
                    if (state.confirmingQuit) QuitConfirm(state, selectedRow, highlightSelection, onQuitChoice)
                    else LogPicker(state, model, selectedRow, highlightSelection, onLogChoice)
                }
                portrait -> Column(body, verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    PageTabs(state, controller, onPage)
                    Rows(state, model, scrollState, selectedRow, highlightSelection, Modifier.weight(1f).fillMaxWidth(), onSelect, onAction, onAdjust, onChoose, onSet, onSetDone)
                }
                else -> Row(body, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    PageRail(state, controller, short, onPage, modifier = chromeSwipe)
                    VerticalDivider(thickness = 1.dp, color = c.line)
                    Rows(state, model, scrollState, selectedRow, highlightSelection, Modifier.weight(1f).fillMaxHeight(), onSelect, onAction, onAdjust, onChoose, onSet, onSetDone)
                }
            }
            if (!dialog && portrait && model.savedChanges > 0) SavedLine(model, short) { onPage(InGamePage.SESSION) }
            if (controller) {
                val swap = LocalSwapConfirm.current
                CHints(listOf(XdHint(if (swap) "B" else "A", stringResource(R.string.xd_hint_select)),
                    XdHint("◀/▶", stringResource(R.string.menu_hint_adjust)),
                    XdHint("LB/RB", stringResource(R.string.menu_hint_categories)),
                    XdHint(if (swap) "A" else "B", stringResource(R.string.xd_close)) { onDismiss() }),
                    Modifier.clip(RoundedCornerShape(12.dp)), scrim = false)
            } else if (!dialog && portrait) {
                Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    XdButton(stringResource(R.string.menu_continue), { onAction(InGameAction.RESUME) }, kind = XdButtonKind.PRIMARY,
                        icon = XdIcons.play, modifier = Modifier.weight(1f))
                    XdButton(stringResource(R.string.menu_exit_game), { onAction(InGameAction.QUIT) }, kind = XdButtonKind.GHOST, icon = XdIcons.exit)
                }
            }
        }
    }
}

/** The game and its state; in landscape also the kept changes (a chip to Session) and "Exit game". */
@Composable
private fun Head(
    model: InGameMenuModel,
    controller: Boolean,
    compactActions: Boolean,
    onClose: () -> Unit,
    onQuit: () -> Unit,
    onChanges: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val c = Xd.colors
    Row(modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
        if (model.art != null) AsyncImage(model.art, null, Modifier.size(36.dp, 46.dp).clip(RoundedCornerShape(7.dp)), contentScale = ContentScale.Crop)
        Column(Modifier.weight(1f)) {
            Text(model.gameName ?: stringResource(R.string.app_name), style = XdText.h2, color = c.fg, maxLines = 1, overflow = TextOverflow.Ellipsis)
            val subtitle = listOfNotNull(
                stringResource(if (model.paused) R.string.xd_menu_paused else R.string.xd_menu_running),
                model.clock?.takeIf { it.isNotBlank() },
            ).joinToString(" · ")
            Text(subtitle, style = XdText.smallNum, color = c.fg3,
                maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
        if (compactActions && model.savedChanges > 0) {
            val pillShape = RoundedCornerShape(50)
            Row(
                Modifier
                    .heightIn(min = 34.dp)
                    .clip(pillShape)
                    .background(c.acc.copy(alpha = 0.12f))
                    .border(1.dp, c.acc.copy(alpha = 0.36f), pillShape)
                    .clickable(role = Role.Button, onClick = onChanges)
                    .padding(horizontal = 10.dp, vertical = 4.dp),
                verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Icon(XdIcons.save, null, Modifier.size(14.dp), tint = c.acc)
                Text(pluralStringResource(R.plurals.menu_saved_chip, model.savedChanges, model.savedChanges), style = XdText.labelSm, color = c.fg2, maxLines = 1)
            }
        }
        if (compactActions && !controller) XdButton(stringResource(R.string.menu_exit_game), onQuit, kind = XdButtonKind.GHOST, icon = XdIcons.exit)
        if (!controller) XdIconButton(XdIcons.x, stringResource(R.string.menu_continue), onClose, size = 40.dp)
    }
}

@Composable
private fun StatusLine(status: List<MenuStat>) {
    val c = Xd.colors
    val scroll = rememberScrollState()
    val shape = RoundedCornerShape(XdRadius.md)
    Row(
        Modifier
            .fillMaxWidth()
            .clip(shape)
            .background(Color.White.copy(alpha = 0.05f))
            .border(1.dp, c.line, shape)
            .horizontalScrollFade(scroll)
            .horizontalScroll(scroll)
            .padding(horizontal = 12.dp, vertical = 6.dp),
        horizontalArrangement = Arrangement.spacedBy(16.dp), verticalAlignment = Alignment.CenterVertically,
    ) {
        for (s in status) {
            Text(buildAnnotatedString {
                s.label?.let { append(it); append(' ') }
                withStyle(SpanStyle(fontWeight = FontWeight.Bold, color = c.fg)) { append(s.value) }
                s.unit?.let { append(' '); append(it) }
            }, style = XdText.smallNum, color = c.fg2, maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
    }
}

/** Landscape: the categories down the side, icon over label; LB and RB at the ends with a pad. */
@Composable
private fun PageRail(
    state: InGameMenuState,
    controller: Boolean,
    short: Boolean,
    onPage: (InGamePage) -> Unit,
    modifier: Modifier = Modifier,
) {
    val c = Xd.colors
    val scroll = rememberScrollState()
    val rbInView = remember { BringIntoViewRequester() }
    LaunchedEffect(controller, state.page) {
        if (controller && state.page == InGamePage.entries.last()) {
            withFrameNanos { }
            rbInView.bringIntoView()
        }
    }
    BoxWithConstraints(modifier.width(if (short) 80.dp else 88.dp).fillMaxHeight()) {
        val compact = short || maxHeight < 330.dp
        val iconSize = if (compact) 18.dp else 20.dp
        val padV = if (compact) 4.dp else 7.dp
        Column(
            Modifier.fillMaxSize().verticalScrollFade(scroll).verticalScroll(scroll),
            verticalArrangement = Arrangement.spacedBy(if (compact) 3.dp else 4.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
        ) {
            if (controller) ButtonGlyph("LB", size = if (compact) 20.dp else 22.dp)
            for (page in InGamePage.entries) {
                val selected = page == state.page
                val source = remember { MutableInteractionSource() }
                val pressed by source.collectIsPressedAsState()
                val inView = remember { BringIntoViewRequester() }
                LaunchedEffect(selected) { if (selected) { withFrameNanos { }; inView.bringIntoView() } }
                val shape = RoundedCornerShape(XdRadius.md)
                val bg = when {
                    selected -> c.acc.copy(alpha = 0.16f)
                    pressed -> c.s2
                    else -> Color.Transparent
                }
                Column(
                    Modifier
                        .bringIntoViewRequester(inView)
                        .fillMaxWidth()
                        .heightIn(min = if (compact) 40.dp else 48.dp)
                        .clip(shape)
                        .background(bg)
                        .then(if (selected) Modifier.border(1.dp, c.acc.copy(alpha = 0.45f), shape) else Modifier)
                        .clickable(interactionSource = source, indication = null, role = Role.Tab) { onPage(page) }
                        .semantics { this.selected = selected }
                        .padding(horizontal = 4.dp, vertical = padV),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(2.dp, Alignment.CenterVertically),
                ) {
                    Icon(page.icon(), null, Modifier.size(iconSize), tint = if (selected) c.acc else c.fg3)
                    Text(
                        page.label(),
                        style = XdText.labelSm.copy(fontSize = if (compact) 11.sp else 11.5.sp),
                        color = if (selected) c.acc else c.fg2,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }
            if (controller) Box(Modifier.bringIntoViewRequester(rbInView)) {
                ButtonGlyph("RB", size = if (compact) 20.dp else 22.dp)
            }
        }
    }
}

/** Portrait: the categories as tabs along the top. */
@Composable
private fun PageTabs(state: InGameMenuState, controller: Boolean, onPage: (InGamePage) -> Unit) {
    val c = Xd.colors
    val scroll = rememberScrollState()
    Row(
        Modifier.fillMaxWidth().horizontalScrollFade(scroll).horizontalScroll(scroll),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(5.dp),
    ) {
        if (controller) ButtonGlyph("LB")
        for (page in InGamePage.entries) {
            val selected = page == state.page
            val source = remember { MutableInteractionSource() }
            val pressed by source.collectIsPressedAsState()
            val inView = remember { BringIntoViewRequester() }
            LaunchedEffect(selected) { if (selected) { withFrameNanos { }; inView.bringIntoView() } }
            val shape = RoundedCornerShape(50)
            Row(
                Modifier
                    .bringIntoViewRequester(inView)
                    .heightIn(min = 38.dp)
                    .clip(shape)
                    .background(when { selected -> c.acc.copy(alpha = 0.18f); pressed -> c.s2; else -> Color.Transparent })
                    .then(if (selected) Modifier.border(1.dp, c.acc.copy(alpha = 0.45f), shape) else Modifier)
                    .clickable(interactionSource = source, indication = null, role = Role.Tab) { onPage(page) }
                    .semantics { this.selected = selected }
                    .padding(horizontal = 12.dp, vertical = 6.dp),
                verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Icon(page.icon(), null, Modifier.size(16.dp), tint = if (selected) c.acc else c.fg3)
                Text(page.label(), style = XdText.labelSm, color = if (selected) c.acc else c.fg2, maxLines = 1, overflow = TextOverflow.Ellipsis)
            }
        }
        if (controller) ButtonGlyph("RB")
    }
}

/** The category's rows in their groups, then its notes. */
@Composable
private fun Rows(
    state: InGameMenuState,
    model: InGameMenuModel,
    scrollState: ScrollState,
    selectedRow: BringIntoViewRequester,
    highlightSelection: Boolean,
    modifier: Modifier,
    onSelect: (Int) -> Unit,
    onAction: (InGameAction) -> Unit,
    onAdjust: (InGameAction, Int) -> Unit,
    onChoose: (InGameAction, Int) -> Unit,
    onSet: (InGameAction, Float) -> Unit,
    onSetDone: (InGameAction) -> Unit,
) {
    Column(modifier.verticalScrollFade(scrollState).verticalScroll(scrollState), verticalArrangement = Arrangement.spacedBy(6.dp)) {
        if (state.page == InGamePage.HUD) model.hudPreview?.let { HudPreviewBox(it) }
        var group: MenuGroup? = null
        state.actions().forEachIndexed { index, action ->
            val here = if (action == InGameAction.MORE_OPTIONS) null else groupOf(state.page, action)
            if (here != null && here !== group) {
                group = here
                here.title?.let { GroupHead(stringResource(it), first = index == 0) }
            }
            val selected = index == state.selected
            val value = model.values[action] ?: MenuValue()
            val rowModifier = if (selected) Modifier.bringIntoViewRequester(selectedRow) else Modifier
            if (action == InGameAction.MORE_OPTIONS) {
                GuestPanelOption(
                    label = if (state.page in state.advanced) stringResource(R.string.menu_fewer_options)
                    else stringResource(R.string.menu_more_options, state.advancedCount()),
                    selected = selected,
                    highlightSelection = highlightSelection,
                    subtle = true,
                    modifier = rowModifier.padding(top = 4.dp),
                    onClick = { onSelect(index); onAction(action) },
                )
            } else {
                MenuRow(action, value, selected, highlightSelection, if (selected && highlightSelection) state.chip else -1, rowModifier,
                    onClick = { onSelect(index); onAction(action) },
                    onAdjust = { delta -> onSelect(index); onAdjust(action, delta) },
                    onChoose = { option -> onSelect(index); onChoose(action, option) },
                    onSet = { fraction -> onSelect(index); onSet(action, fraction) },
                    onSetDone = { onSetDone(action) })
            }
        }
        model.notes[state.page].orEmpty().forEach { MenuNote(it, Modifier.padding(top = 4.dp)) }
        Spacer(Modifier.height(6.dp))
    }
}

/** Round 2: the HUD as set now, over a dark stand-in for the game, with steady sample figures. */
@Composable
private fun HudPreviewBox(preview: HudPreview) {
    val c = Xd.colors
    val shape = RoundedCornerShape(12.dp)
    val sample = remember {
        xendroid.compose.HudSample(fps = 60.0, frameMs = 16.7, submissionsPerSecond = 60.0, cpu = 42f, gpu = 76, ramUsed = 6_600_000_000L,
            ramTotal = 11_500_000_000L, batteryCelsius = 38.5f, socCelsius = 64f,
            power = xendroid.compose.PowerReading(watts = 5.8, percent = 81, pluggedIn = false, minutesLeft = 142, minutesToFull = null),
            gpuMemory = 1_300_000_000L)
    }
    val graph = remember { List(60) { i -> 57f + 3f * kotlin.math.sin(i / 3f) - if (i in 40..42) 18f else 0f } }
    val scale = preview.scale.coerceIn(0.6f, 1.1f)
    Box(
        Modifier
            .fillMaxWidth()
            .heightIn(min = 72.dp)
            .clip(shape)
            .background(androidx.compose.ui.graphics.Brush.linearGradient(listOf(Color(0xFF1C2A33), Color(0xFF3B3022))))
            .border(1.dp, c.line, shape)
            .padding(6.dp),
        contentAlignment = Alignment.Center,
    ) {
        if (preview.style.layout == xendroid.compose.core.HudLayout.HORIZONTAL) {
            Box(
                Modifier
                    .fillMaxWidth()
                    .align(if (preview.style.edge == xendroid.compose.core.HudEdge.TOP) Alignment.TopCenter else Alignment.BottomCenter),
                contentAlignment = Alignment.Center,
            ) {
                xendroid.compose.HudBar(
                    sample, preview.detail, preview.metrics, preview.look, preview.style, scale,
                    graph = if (preview.style.graph) graph else null,
                )
            }
        } else {
            xendroid.compose.HudView(sample, preview.detail, preview.metrics, preview.look, scale,
                style = preview.style, graph = if (preview.style.graph) graph else null)
        }
    }
}

@Composable
private fun GroupHead(text: String, first: Boolean) {
    Text(text.uppercase(), style = XdText.cardHead.copy(fontSize = 10.5.sp), color = Xd.colors.fg3,
        modifier = Modifier.padding(start = 4.dp, top = if (first) 0.dp else 10.dp, bottom = 2.dp))
}

/** A row of the menu: the frame (the controller's highlight), the title, and its control by kind. */
@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun MenuRow(
    action: InGameAction,
    value: MenuValue,
    selected: Boolean,
    highlightSelection: Boolean,
    /** The chip under the controller's cursor (MULTI); -1 when the row is not selected. */
    chip: Int,
    modifier: Modifier,
    onClick: () -> Unit,
    onAdjust: (Int) -> Unit,
    onChoose: (Int) -> Unit,
    onSet: (Float) -> Unit,
    onSetDone: () -> Unit,
) {
    val c = Xd.colors
    val shape = RoundedCornerShape(12.dp)
    val kind = action.kind
    val visualFocus = selected && highlightSelection
    // Pills, chips and the slider take their own taps; the other rows act on a tap anywhere.
    val tappable = kind == RowKind.TOGGLE || kind == RowKind.CYCLE || kind == RowKind.BUTTON
    Column(
        modifier.fillMaxWidth().heightIn(min = 48.dp)
            // U02: the controller's highlight is the screen reader's "selected", for the row and its title.
            .semantics(mergeDescendants = true) { this.selected = selected }
            .clip(shape)
            .background(if (visualFocus) c.acc.copy(alpha = 0.2f).compositeOver(c.solid(c.s1)) else c.s1)
            .border(if (visualFocus) 2.dp else 1.dp, if (visualFocus) c.acc else c.line, shape)
            .then(if (tappable) Modifier.clickable(enabled = value.enabled, role = Role.Button, onClick = onClick) else Modifier)
            .alpha(if (value.enabled) 1f else 0.45f)
            .padding(horizontal = 14.dp, vertical = 9.dp),
        verticalArrangement = Arrangement.spacedBy(7.dp),
    ) {
        val title = action.title()
        val danger = action == InGameAction.QUIT
        when (kind) {
            RowKind.CHOICE, RowKind.MULTI -> {
                TitleLine(title, value, danger)
                FlowRow(horizontalArrangement = Arrangement.spacedBy(6.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    value.options.forEachIndexed { i, option ->
                        val on = if (kind == RowKind.CHOICE) i == value.selected else i in value.checked
                        OptionPill(option, on, check = kind == RowKind.MULTI, cursor = kind == RowKind.MULTI && i == chip,
                            enabled = value.enabled) { onChoose(i) }
                    }
                }
            }
            RowKind.SLIDER -> {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Box(Modifier.weight(1f)) { TitleLine(title, value.copy(text = null), danger) }
                    value.text?.let { Text(it, style = XdText.mono.copy(fontSize = 12.5.sp), color = c.fg) }
                }
                Slider(value = value.fraction, onValueChange = onSet, onValueChangeFinished = onSetDone, steps = value.steps, enabled = value.enabled,
                    modifier = Modifier.fillMaxWidth().heightIn(min = 36.dp),
                    colors = SliderDefaults.colors(thumbColor = c.acc, activeTrackColor = c.acc, inactiveTrackColor = c.solid(c.s4),
                        activeTickColor = c.onAcc.copy(alpha = 0.4f), inactiveTickColor = c.fg3.copy(alpha = 0.4f)))
            }
            else -> Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                Column(Modifier.weight(1f)) {
                    TitleLine(title, value, danger, under = kind != RowKind.CYCLE && kind != RowKind.INFO)
                    if (kind == RowKind.INFO) value.text?.let { Text(it, style = XdText.small, color = c.fg2, maxLines = 3, overflow = TextOverflow.Ellipsis) }
                }
                when (kind) {
                    RowKind.TOGGLE -> XdSwitch(value.on, { onClick() }, enabled = value.enabled)
                    RowKind.CYCLE -> XdStepper(value.text.orEmpty(), { onAdjust(-1) }, { onAdjust(1) }, enabled = value.enabled, minLabelWidth = 72.dp)
                    RowKind.BUTTON -> if (!danger) Icon(XdIcons.chevR, null, Modifier.size(16.dp), tint = c.fg3)
                    else -> {}
                }
            }
        }
        value.note?.let { Text(it, style = XdText.note, color = c.fg3) }
    }
}

/** The title, "this game" when the value is the game's own, and (switches, buttons) the line under it. */
@Composable
private fun TitleLine(title: String, value: MenuValue, danger: Boolean, under: Boolean = false) {
    val c = Xd.colors
    Column {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            Text(title, style = XdText.label, color = if (danger) c.dangerText else c.fg, maxLines = 2, overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f, fill = false))
            if (value.own) Text(stringResource(R.string.menu_tag_game), style = XdText.tiny.copy(fontWeight = FontWeight.Bold), color = c.acc,
                modifier = Modifier.clip(RoundedCornerShape(6.dp)).background(c.acc.copy(alpha = 0.14f)).padding(horizontal = 6.dp, vertical = 2.dp))
        }
        if (under) value.text?.let { Text(it, style = XdText.small, color = c.fg3, maxLines = 2, overflow = TextOverflow.Ellipsis) }
    }
}

/** A choice of a CHOICE row (a pill) or of a MULTI row (a chip with a check). */
@Composable
private fun OptionPill(text: String, on: Boolean, check: Boolean, cursor: Boolean, enabled: Boolean, onClick: () -> Unit) {
    val c = Xd.colors
    val shape = RoundedCornerShape(50)
    Row(
        Modifier
            .heightIn(min = 36.dp)
            .clip(shape)
            .background(if (on) c.acc.copy(alpha = 0.22f).compositeOver(c.solid(c.s2)) else c.s2)
            .then(if (on || cursor) Modifier.border(if (cursor) 2.dp else 1.dp, if (cursor) c.fg else c.acc.copy(alpha = 0.6f), shape) else Modifier)
            .clickable(enabled = enabled, role = if (check) Role.Checkbox else Role.RadioButton, onClick = onClick)
            .semantics { selected = on }
            .padding(horizontal = 12.dp, vertical = 6.dp),
        verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(5.dp),
    ) {
        if (check && on) Icon(XdIcons.check, null, Modifier.size(14.dp), tint = c.acc)
        Text(text, style = XdText.chip, color = if (on) c.fg else c.fg2, maxLines = 1, overflow = TextOverflow.Ellipsis)
    }
}

/** "Kept for Halo 3: 3 changes", over the buttons; a tap goes to the session's options. */
@Composable
private fun SavedLine(model: InGameMenuModel, short: Boolean, onOpen: () -> Unit) {
    val c = Xd.colors
    val shape = RoundedCornerShape(10.dp)
    Row(
        Modifier
            .fillMaxWidth()
            .heightIn(min = 38.dp)
            .clip(shape)
            .background(c.acc.copy(alpha = 0.1f))
            .border(1.dp, c.acc.copy(alpha = 0.32f), shape)
            .clickable(role = Role.Button, onClick = onOpen)
            .padding(horizontal = 12.dp, vertical = if (short) 5.dp else 7.dp),
        verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Icon(XdIcons.save, null, Modifier.size(15.dp), tint = c.acc)
        Text(pluralStringResource(R.plurals.menu_saved_line, model.savedChanges, model.savedChanges, model.gameName ?: stringResource(R.string.app_name)),
            style = XdText.small, color = c.fg2, maxLines = 1, overflow = TextOverflow.Ellipsis, modifier = Modifier.weight(1f))
        Icon(XdIcons.chevR, null, Modifier.size(14.dp), tint = c.fg3)
    }
}

@Composable
private fun QuitConfirm(
    state: InGameMenuState,
    selectedRow: BringIntoViewRequester,
    highlightSelection: Boolean,
    onQuitChoice: (Boolean) -> Unit,
) {
    val c = Xd.colors
    Text(stringResource(R.string.menu_exit_question), style = XdText.h2, color = c.fg, modifier = Modifier.padding(top = 8.dp))
    Text(stringResource(R.string.menu_exit_warning), style = XdText.bodySm, color = c.fg2)
    GuestPanelOption(
        label = stringResource(R.string.menu_cancel), selected = state.selected == 0, highlightSelection = highlightSelection,
        icon = XdIcons.back, onClick = { onQuitChoice(false) },
        modifier = Modifier.padding(top = 6.dp).then(if (state.selected == 0) Modifier.bringIntoViewRequester(selectedRow) else Modifier),
    )
    GuestPanelOption(
        label = stringResource(R.string.menu_exit_game), selected = state.selected == 1, highlightSelection = highlightSelection,
        icon = XdIcons.exit, onClick = { onQuitChoice(true) }, danger = true,
        modifier = if (state.selected == 1) Modifier.bringIntoViewRequester(selectedRow) else Modifier,
    )
}

@Composable
private fun LogPicker(
    state: InGameMenuState,
    model: InGameMenuModel,
    selectedRow: BringIntoViewRequester,
    highlightSelection: Boolean,
    onLogChoice: (Int) -> Unit,
) {
    val c = Xd.colors
    Text(stringResource(R.string.menu_logs_title), style = XdText.h2, color = c.fg)
    Text(stringResource(R.string.xd_menu_logs_note), style = XdText.note, color = c.fg3)
    val labels = listOf(stringResource(R.string.menu_logs_all)) +
        model.logSessions.map { stringResource(R.string.menu_logs_session, it.label, (it.bytes / 1024).toInt()) } +
        stringResource(R.string.menu_back)
    labels.forEachIndexed { index, label ->
        GuestPanelOption(label, selected = state.selected == index, highlightSelection = highlightSelection,
            modifier = if (state.selected == index) Modifier.bringIntoViewRequester(selectedRow) else Modifier,
            onClick = { onLogChoice(index) })
    }
}

@Composable
private fun MenuNote(text: String, modifier: Modifier = Modifier) {
    Text(text, style = XdText.note, color = Xd.colors.fg3, modifier = modifier)
}

private fun InGamePage.icon(): ImageVector = when (this) {
    InGamePage.GRAPHICS -> XdIcons.image
    InGamePage.SYSTEM -> XdIcons.bolt
    InGamePage.HUD -> XdIcons.hud
    InGamePage.CONTROLS -> XdIcons.gamepad
    InGamePage.SESSION -> XdIcons.play
}

@Composable
private fun InGamePage.label(): String = stringResource(
    when (this) {
        InGamePage.GRAPHICS -> R.string.menu_tab_graphics
        InGamePage.SYSTEM -> R.string.menu_tab_system
        InGamePage.HUD -> R.string.menu_tab_hud
        InGamePage.CONTROLS -> R.string.menu_tab_controls
        InGamePage.SESSION -> R.string.menu_tab_session
    },
)

/** The row's name; its value comes from the host ([MenuValue]). */
@Composable
internal fun InGameAction.title(): String = stringResource(
    when (this) {
        InGameAction.DISPLAY_MODE -> R.string.menu_t_display
        InGameAction.SCALING_EFFECT -> R.string.menu_t_scaling
        InGameAction.ANTIALIASING -> R.string.menu_t_aa
        InGameAction.SHARPNESS -> R.string.menu_t_sharpness
        InGameAction.DITHER -> R.string.menu_t_dither
        InGameAction.COLOR_FILTER -> R.string.menu_t_color_filter
        InGameAction.STRETCH -> R.string.menu_t_stretch
        InGameAction.EXTERNAL_DISPLAY -> R.string.menu_t_tv
        InGameAction.SECONDARY_DASHBOARD -> R.string.menu_t_secondary_dashboard
        InGameAction.TV_MARGIN -> R.string.menu_tv_margin_title
        InGameAction.DRIVER_INFO -> R.string.menu_group_driver
        InGameAction.ZEROFG -> R.string.menu_t_zerofg
        InGameAction.ZEROFG_MULTIPLIER -> R.string.menu_t_zerofg_multiplier
        InGameAction.WINFG -> R.string.menu_t_winfg
        InGameAction.WINFG_PRESET -> R.string.menu_t_winfg_preset
        InGameAction.LSFG -> R.string.menu_t_lsfg
        InGameAction.LSFG_MULTIPLIER -> R.string.menu_t_lsfg_multiplier
        InGameAction.LSFG_TARGET -> R.string.menu_t_lsfg_target
        InGameAction.IMPORT_LSFG_DLL -> R.string.menu_import_lsfg
        InGameAction.CLEAR_LSFG_CACHE -> R.string.menu_clear_lsfg
        InGameAction.FPS_LIMIT -> R.string.menu_t_fps
        InGameAction.REFRESH_RATE -> R.string.menu_refresh_rate
        InGameAction.SUSTAINED_PERFORMANCE -> R.string.menu_t_sustained
        InGameAction.PERFORMANCE_HINTS -> R.string.menu_hints
        InGameAction.BACKGROUND_POLICY -> R.string.menu_background
        InGameAction.SMOOTH_SHADERS -> R.string.menu_t_smooth_shaders
        InGameAction.MSAA_4X_AS_2X -> R.string.menu_t_msaa_2x
        InGameAction.CUTOUT_TRANSPARENCY -> R.string.menu_t_cutout
        InGameAction.SHADING_RATE -> R.string.menu_t_shading_rate
        InGameAction.PERFORMANCE_HUD -> R.string.menu_t_hud
        InGameAction.HUD_LAYOUT -> R.string.menu_t_hud_layout
        InGameAction.HUD_STYLE -> R.string.menu_t_hud_detail
        InGameAction.HUD_METRICS -> R.string.menu_t_hud_metrics
        InGameAction.HUD_POSITION -> R.string.menu_t_hud_position
        InGameAction.HUD_LOOK -> R.string.menu_t_hud_look
        InGameAction.HUD_SIZE -> R.string.menu_t_hud_size
        InGameAction.HUD_OPACITY -> R.string.menu_t_hud_opacity
        InGameAction.HUD_COLORS -> R.string.menu_t_hud_colors
        InGameAction.TOUCH_CONTROLS -> R.string.menu_t_touch
        InGameAction.CONTROL_STYLE -> R.string.menu_t_control_style
        InGameAction.ADAPTIVE_STICKS -> R.string.menu_t_adaptive
        InGameAction.TOUCH_CAMERA -> R.string.menu_t_touch_camera
        InGameAction.EDIT_TOUCH_LAYOUT -> R.string.menu_t_edit_layout
        InGameAction.SPLIT_SCREEN -> R.string.menu_split_title
        InGameAction.CONTROLLER_RUMBLE -> R.string.menu_rumble
        InGameAction.KEY_MAPPING -> R.string.lib_menu_keymap
        InGameAction.PHONE_CONTROLLERS -> R.string.menu_phone_controllers
        InGameAction.UNBUFFERED_INPUT -> R.string.menu_unbuffered_title
        InGameAction.GYRO_CAMERA -> R.string.menu_gyro_camera
        InGameAction.GYRO_AIM -> R.string.menu_gyro_aim_title
        InGameAction.GYRO_SENSITIVITY -> R.string.menu_t_gyro_sensitivity
        InGameAction.GYRO_CALIBRATE -> R.string.menu_t_gyro_calibrate
        InGameAction.SAVE_STATES -> R.string.menu_t_save_states
        InGameAction.VOLUME -> R.string.menu_t_volume
        InGameAction.MUTE -> R.string.menu_t_mute
        InGameAction.PAUSE_ON_OPEN -> R.string.menu_t_pause
        InGameAction.AUTO_SAVE -> R.string.menu_t_autosave
        InGameAction.UNDO_SESSION -> R.string.menu_t_undo
        InGameAction.MAKE_GLOBAL -> R.string.menu_t_global
        InGameAction.MARK_SCENE -> R.string.menu_t_mark
        InGameAction.SHARE_LOGS -> R.string.menu_share_logs
        InGameAction.SCREENSHOT -> R.string.menu_t_screenshot
        InGameAction.CAPTURE_FRAME -> R.string.menu_t_capture_frame
        InGameAction.RESUME -> R.string.menu_continue
        InGameAction.QUIT -> R.string.menu_exit_game
        InGameAction.MORE_OPTIONS -> R.string.menu_fewer_options
    },
)

internal fun formatMenuDriverStat(
    driverName: String,
    driverInfo: String,
    label: String,
    maxChars: Int = 36,
): String {
    val cleanName = driverName.trim()
    val cleanInfo = driverInfo.trim()
    val combined = when {
        cleanName.isEmpty() -> cleanInfo
        cleanInfo.isEmpty() -> cleanName
        cleanInfo.startsWith(cleanName, ignoreCase = true) -> cleanInfo
        else -> "$cleanName $cleanInfo"
    }.replace(Regex("\\s+"), " ").ifBlank { label.trim() }
    if (maxChars <= 0) return ""
    if (combined.length <= maxChars) return combined
    if (maxChars == 1) return "…"
    val trimmed = combined.take(maxChars - 1).trimEnd(' ', '(', '[', '-', '/', ',', ':', ';')
    return (if (trimmed.isNotEmpty()) trimmed else combined.take(maxChars - 1)) + "…"
}
