package xendroid.compose.ui.panel

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.DrawerValue
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.ModalDrawerSheet
import androidx.compose.material3.ModalNavigationDrawer
import androidx.compose.material3.Slider
import androidx.compose.material3.SliderDefaults
import androidx.compose.material3.Text
import androidx.compose.material3.rememberDrawerState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.launch
import xendroid.compose.R
import xendroid.compose.ui.design.Xd
import xendroid.compose.ui.design.XdButton
import xendroid.compose.ui.design.XdButtonKind
import xendroid.compose.ui.design.XdIcons
import xendroid.compose.ui.design.XdLogo
import xendroid.compose.ui.design.XdSheet
import xendroid.compose.ui.design.XdSwitch
import xendroid.compose.ui.design.XdText
import xendroid.compose.ui.design.part
import xendroid.compose.ui.design.verticalScrollFade
import kotlin.math.roundToInt

private val legacyFpsSteps = listOf(30, 45, 60, 90, 120)

@Composable
fun GuestSidePanel(
    fpsLimit: Int,
    onFpsLimitChange: (Int) -> Unit,
    performanceOverlayEnabled: Boolean,
    onPerformanceOverlayChange: (Boolean) -> Unit,
    fullscreenStretchEnabled: Boolean,
    onFullscreenStretchChange: (Boolean) -> Unit,
    onExitEmulation: () -> Unit,
    content: @Composable () -> Unit,
) {
    val c = Xd.colors
    val drawerState = rememberDrawerState(DrawerValue.Closed)
    val scope = rememberCoroutineScope()
    val pendingFullscreenStretch = remember { mutableStateOf<Boolean?>(null) }
    val showExitDialog = remember { mutableStateOf(false) }
    val scrollState = rememberScrollState()
    val drawerShape = RoundedCornerShape(topEnd = 22.dp, bottomEnd = 22.dp)

    BackHandler(enabled = drawerState.isOpen) {
        scope.launch { drawerState.close() }
    }

    ModalNavigationDrawer(
        drawerState = drawerState,
        scrimColor = c.scrim,
        drawerContent = {
            ModalDrawerSheet(
                modifier = Modifier
                    .fillMaxHeight()
                    .widthIn(min = 264.dp, max = 360.dp)
                    .fillMaxWidth(0.78f)
                    .border(1.dp, c.panelBorder, drawerShape),
                drawerShape = drawerShape,
                drawerContainerColor = c.solid(c.sheet),
                drawerContentColor = c.fg,
                drawerTonalElevation = 0.dp,
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxHeight()
                        .windowInsetsPadding(WindowInsets.safeDrawing.part(top = true, start = true, bottom = true))
                        .verticalScrollFade(scrollState)
                        .verticalScroll(scrollState)
                        .padding(horizontal = 18.dp, vertical = 18.dp),
                    verticalArrangement = Arrangement.spacedBy(16.dp),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        XdLogo(size = 28.dp)
                        Column(Modifier.weight(1f)) {
                            Text(
                                text = stringResource(R.string.app_name),
                                style = XdText.h2,
                                color = c.fg,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                            Text(
                                text = stringResource(R.string.ab_creator),
                                style = XdText.small,
                                color = c.fg3,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }

                    HorizontalDivider(thickness = 1.dp, color = c.line)

                    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text(stringResource(R.string.menu_t_fps), style = XdText.label, color = c.fg)
                            Text("$fpsLimit FPS", style = XdText.monoNum, color = c.acc)
                        }
                        Slider(
                            value = legacyFpsSteps.indexOf(fpsLimit).let { if (it >= 0) it.toFloat() else 2f },
                            onValueChange = { value ->
                                val index = value.roundToInt().coerceIn(0, legacyFpsSteps.lastIndex)
                                onFpsLimitChange(legacyFpsSteps[index])
                            },
                            valueRange = 0f..4f,
                            steps = 3,
                            modifier = Modifier.fillMaxWidth(),
                            colors = SliderDefaults.colors(
                                thumbColor = c.acc,
                                activeTrackColor = c.acc,
                                inactiveTrackColor = c.solid(c.s4),
                            ),
                        )
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                        ) {
                            for (tick in legacyFpsSteps) {
                                Text(tick.toString(), style = XdText.tinyNum, color = c.fg3)
                            }
                        }
                    }

                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(12.dp),
                    ) {
                        Column(modifier = Modifier.weight(1f)) {
                            Text(stringResource(R.string.menu_t_hud), style = XdText.label, color = c.fg)
                            Text(stringResource(R.string.xd_menu_hud_sub), style = XdText.small, color = c.fg3)
                        }
                        XdSwitch(
                            checked = performanceOverlayEnabled,
                            onCheckedChange = onPerformanceOverlayChange,
                        )
                    }

                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(12.dp),
                    ) {
                        Column(modifier = Modifier.weight(1f)) {
                            Text(stringResource(R.string.menu_t_stretch), style = XdText.label, color = c.fg)
                            Text(stringResource(R.string.xd_menu_stretch_sub), style = XdText.small, color = c.fg3)
                        }
                        XdSwitch(
                            checked = fullscreenStretchEnabled,
                            onCheckedChange = { enabled -> pendingFullscreenStretch.value = enabled },
                        )
                    }

                    Spacer(modifier = Modifier.weight(1f))
                    HorizontalDivider(thickness = 1.dp, color = c.line)

                    XdButton(
                        text = stringResource(R.string.menu_exit_game),
                        onClick = { showExitDialog.value = true },
                        kind = XdButtonKind.DANGER,
                        icon = XdIcons.exit,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            }
        },
        content = content,
    )

    pendingFullscreenStretch.value?.let { requestedValue ->
        XdSheet(
            onDismiss = { pendingFullscreenStretch.value = null },
            title = stringResource(R.string.xd_menu_restart_title),
            actions = {
                XdButton(
                    text = stringResource(R.string.menu_cancel),
                    onClick = { pendingFullscreenStretch.value = null },
                    kind = XdButtonKind.GHOST,
                )
                XdButton(
                    text = stringResource(R.string.xd_menu_restart_action),
                    onClick = {
                        pendingFullscreenStretch.value = null
                        onFullscreenStretchChange(requestedValue)
                    },
                    kind = XdButtonKind.PRIMARY,
                )
            },
        ) {
            Text(stringResource(R.string.xd_menu_restart_body), style = XdText.body, color = c.fg2)
        }
    }

    if (showExitDialog.value) {
        XdSheet(
            onDismiss = { showExitDialog.value = false },
            title = stringResource(R.string.menu_exit_question),
            actions = {
                XdButton(
                    text = stringResource(R.string.menu_cancel),
                    onClick = { showExitDialog.value = false },
                    kind = XdButtonKind.GHOST,
                )
                XdButton(
                    text = stringResource(R.string.menu_exit_game),
                    onClick = {
                        showExitDialog.value = false
                        onExitEmulation()
                    },
                    kind = XdButtonKind.DANGER,
                    icon = XdIcons.exit,
                )
            },
        ) {
            Text(stringResource(R.string.menu_exit_warning), style = XdText.body, color = c.fg2)
        }
    }
}
