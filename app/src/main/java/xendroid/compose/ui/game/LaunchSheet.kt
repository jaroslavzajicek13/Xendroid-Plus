package xendroid.compose.ui.game

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import xendroid.compose.R
import xendroid.compose.core.LaunchOptions
import xendroid.compose.data.MultiXexScanner
import xendroid.compose.data.PlayableProfile
import xendroid.compose.driver.InstalledDriverPackage
import xendroid.compose.driver.InstalledDrivers
import xendroid.compose.settings.GameSettingsViewModel
import xendroid.compose.settings.SettingsSchema
import xendroid.compose.ui.design.Xd
import xendroid.compose.ui.design.XdButton
import xendroid.compose.ui.design.XdButtonKind
import xendroid.compose.ui.design.XdIcons
import xendroid.compose.ui.design.XdLayout
import xendroid.compose.ui.design.XdNote
import xendroid.compose.ui.design.XdSegmented
import xendroid.compose.ui.design.XdSelect
import xendroid.compose.ui.design.XdSheet
import xendroid.compose.ui.design.XdSheetOption
import xendroid.compose.ui.design.XdSwitch
import xendroid.compose.ui.design.XdTextInput
import xendroid.compose.ui.library.GameLibraryViewModel
import xendroid.compose.ui.settings.driverName

/** What "Start with…" holds while it is open: for this launch only, nothing is saved. */
@Stable
class LaunchFormState {
    /** Who plays as P1 (XUID); null = as configured. */
    var profile by mutableStateOf<String?>(null)
    /** The driver library ("" = the system driver); null = as configured. */
    var driver by mutableStateOf<String?>(null)
    var module by mutableStateOf("")
    var noPatches by mutableStateOf(false)
    var ignoreGameSettings by mutableStateOf(false)
    var commandLine by mutableStateOf("")

    /** The options, with the global values that replace this game's own [overrides]. */
    fun options(overrides: Map<String, String>, inheritedRaw: (String) -> String?): LaunchOptions = LaunchOptions(
        profileXuid = profile,
        driverPath = driver,
        launchModule = module.trim().ifEmpty { null },
        noPatches = noPatches,
        ignoreGameSettings = if (!ignoreGameSettings) emptyMap() else overrides.keys.mapNotNull { key ->
            inheritedRaw(key)?.let { key to it }
        }.toMap(),
        extraCommandLine = commandLine.trim().ifEmpty { null },
    )
}

/** Profiles, installed drivers and discovered XEX modules the form offers, read once off the main thread. */
private class LaunchChoices(
    val profiles: List<PlayableProfile>,
    val p1: String?,
    val drivers: List<InstalledDriverPackage>,
    val xexTargets: List<MultiXexScanner.XexTarget> = emptyList(),
)

/**
 * The options of "Start with…": profile, driver, executable, without patches, without this
 * game's settings, extra command line. Shared by the sheet (touch) and the section (controller).
 */
@Composable
fun LaunchForm(
    state: LaunchFormState,
    library: GameLibraryViewModel,
    settings: GameSettingsViewModel?,
    overrides: Map<String, String>,
    patchesOn: Int?,
    modifier: Modifier = Modifier,
    gameLaunchUri: String? = null,
    gameTitleId: String? = null,
) {
    val c = Xd.colors
    var choices by remember { mutableStateOf<LaunchChoices?>(null) }
    LaunchedEffect(gameLaunchUri, gameTitleId) {
        val (profiles, p1) = library.launchProfiles()
        val (drivers, xexTargets) = withContext(Dispatchers.IO) {
            val drvs = runCatching { InstalledDrivers.list(xendroid.compose.Application.get_custom_driver_dir()) }.getOrDefault(emptyList())
            val xexs = runCatching { MultiXexScanner.discover(gameLaunchUri, gameTitleId) }.getOrDefault(emptyList())
            drvs to xexs
        }
        choices = LaunchChoices(profiles, p1, drivers, xexTargets)
    }
    val loaded = choices
    BoxWithConstraints(modifier.fillMaxWidth()) {
        val stack = XdLayout.shouldStackOptionRow(maxWidth.value)
        Column(Modifier.fillMaxWidth(), verticalArrangement = Arrangement.spacedBy(8.dp)) {
            val profiles = loaded?.profiles.orEmpty()
            if (profiles.size > 1) {
                // Who plays as P1 now is chosen until another is picked (picking it again changes nothing).
                val p1 = profiles.firstOrNull { it.xuid.equals(loaded?.p1, ignoreCase = true) }?.xuid
                val options = profiles.map { it.xuid to it.gamertag.ifBlank { it.xuid } }
                XdSheetOption(stringResource(R.string.xd_launch_profile), subtitle = stringResource(R.string.xd_launch_profile_sub), stack = stack) {
                    if (options.size <= 3) XdSegmented(options, state.profile ?: p1, { state.profile = it })
                    else XdSelect(options, state.profile ?: p1, { state.profile = it })
                }
            }
            if (settings?.isCustomDriverSupported == true) {
                val context = androidx.compose.ui.platform.LocalContext.current
                val configured = SettingsSchema.byKey["Vulkan|vulkan_lib_path"]?.let { s -> overrides[s.key] ?: settings.inheritedRaw(s) }.orEmpty()
                val drivers = loaded?.drivers.orEmpty()
                val options = listOf<String?>(null, "") + drivers.map { it.library.absolutePath }
                XdSheetOption(stringResource(R.string.xd_launch_driver),
                    subtitle = stringResource(R.string.xd_launch_driver_sub, driverName(context, configured)), stack = stack) {
                    XdSelect(options.map { p ->
                        p to when (p) {
                            null -> stringResource(R.string.xd_launch_driver_configured)
                            "" -> stringResource(R.string.drv_system)
                            else -> drivers.first { it.library.absolutePath == p }.let { d -> listOfNotNull(d.name, d.version).joinToString(" ") }
                        }
                    }, state.driver, { state.driver = it }, maxWidth = 220.dp)
                }
            }
            val xexTargets = loaded?.xexTargets.orEmpty()
            if (xexTargets.size > 1) {
                XdSheetOption(stringResource(R.string.xd_launch_xex_pick), subtitle = stringResource(R.string.xd_launch_xex_pick_sub), stack = stack) {
                    val options = xexTargets.map { it.modulePath to it.displayLabel }
                    XdSelect(options, state.module, { state.module = it }, maxWidth = 240.dp)
                }
            }
            XdSheetOption(stringResource(R.string.xd_launch_module), subtitle = stringResource(R.string.xd_launch_module_sub), stack = stack) {
                XdTextInput(state.module, { state.module = it.take(260) }, placeholder = "default.xex", width = if (stack) 320.dp else 180.dp)
            }
            XdSheetOption(stringResource(R.string.xd_launch_no_patches),
                subtitle = if (patchesOn != null && patchesOn > 0) pluralStringResource(R.plurals.xd_launch_no_patches_sub, patchesOn, patchesOn)
                else stringResource(R.string.xd_launch_no_patches_none)) {
                XdSwitch(state.noPatches, { state.noPatches = it }, contentDescription = stringResource(R.string.xd_launch_no_patches))
            }
            if (settings != null) XdSheetOption(stringResource(R.string.xd_launch_ignore),
                subtitle = if (overrides.isEmpty()) stringResource(R.string.xd_launch_ignore_none)
                else pluralStringResource(R.plurals.xd_launch_ignore_sub, overrides.size, overrides.size)) {
                XdSwitch(state.ignoreGameSettings, { state.ignoreGameSettings = it }, enabled = overrides.isNotEmpty(),
                    contentDescription = stringResource(R.string.xd_launch_ignore))
            }
            XdSheetOption(stringResource(R.string.xd_launch_cl), subtitle = stringResource(R.string.xd_launch_cl_sub), stack = stack) {
                XdTextInput(state.commandLine, { state.commandLine = it.take(512) }, placeholder = stringResource(R.string.xd_launch_cl_none),
                    width = if (stack) 320.dp else 180.dp)
            }
            XdNote(stringResource(R.string.xd_launch_note), icon = XdIcons.info)
        }
    }
}

/** "Start with…" as a sheet (touch): the form, Cancel and Play. */
@Composable
fun LaunchSheet(
    gameName: String,
    state: LaunchFormState,
    library: GameLibraryViewModel,
    settings: GameSettingsViewModel?,
    overrides: Map<String, String>,
    patchesOn: Int?,
    onPlay: (LaunchOptions) -> Unit,
    onDismiss: () -> Unit,
    gameLaunchUri: String? = null,
    gameTitleId: String? = null,
) {
    XdSheet(onDismiss = onDismiss, title = stringResource(R.string.xd_game_sec_launch),
        subtitle = stringResource(R.string.xd_launch_sub, gameName),
        actions = {
            XdButton(stringResource(R.string.xd_cancel), onDismiss, kind = XdButtonKind.GHOST)
            XdButton(stringResource(R.string.lib_play), {
                onPlay(state.options(overrides) { key -> SettingsSchema.byKey[key]?.let { settings?.inheritedRaw(it) } })
            }, kind = XdButtonKind.PRIMARY, icon = XdIcons.play)
        }) {
        LaunchForm(state, library, settings, overrides, patchesOn, gameLaunchUri = gameLaunchUri, gameTitleId = gameTitleId)
    }
}
