package xendroid.compose.ui.design

import android.provider.Settings
import androidx.compose.material3.ColorScheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Typography
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.Immutable
import androidx.compose.runtime.ReadOnlyComposable
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.runtime.remember
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.compositeOver
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.Font
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontVariation
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.TextUnit
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.em
import androidx.compose.ui.unit.sp
import xendroid.compose.R
import kotlin.math.max
import kotlin.math.min

/** Primitive -> semantic spacing scale on a 4/8 dp rhythm. */
object XdSpace {
    val xxs: Dp = 2.dp
    val xs: Dp = 4.dp
    val sm: Dp = 8.dp
    val md: Dp = 12.dp
    val lg: Dp = 16.dp
    val xl: Dp = 20.dp
    val xxl: Dp = 24.dp
}

/** Component corner radius tokens. */
object XdRadius {
    val xs: Dp = 6.dp
    val sm: Dp = 9.dp
    val md: Dp = 12.dp
    val lg: Dp = 16.dp
    val sheet: Dp = 22.dp
    val pill: Int = 50
}

/** Shared sizing & touch-target tokens (Android 48 dp minimum). */
object XdSize {
    val touchMin: Dp = 48.dp
    val iconSm: Dp = 16.dp
    val iconMd: Dp = 20.dp
    val iconLg: Dp = 24.dp
    val railWidth: Dp = 72.dp
    val railItemWidth: Dp = 60.dp
    val scrollFade: Dp = 20.dp
}

/** Motion duration tokens; pair with [rememberReducedMotion] to honor system accessibility settings. */
object XdMotion {
    const val FAST_MS: Int = 140
    const val NORMAL_MS: Int = 210
    const val EXIT_MS: Int = 160
    const val CAROUSEL_MS: Int = 260
}

/** True when Android's "Remove animations" (animator_duration_scale == 0) is active. */
@Composable
fun rememberReducedMotion(): Boolean {
    val context = LocalContext.current
    return remember(context) {
        runCatching {
            Settings.Global.getFloat(context.contentResolver, Settings.Global.ANIMATOR_DURATION_SCALE, 1f) == 0f
        }.getOrDefault(false)
    }
}

/** WCAG 2.x relative contrast ratio between two opaque colors (1.0..21.0). */
fun contrastRatio(foreground: Color, background: Color): Float {
    val fg = if (foreground.alpha < 1f) foreground.compositeOver(background) else foreground
    val l1 = fg.luminance()
    val l2 = background.luminance()
    return (max(l1, l2) + 0.05f) / (min(l1, l2) + 0.05f)
}

/**
 * The redesign's tokens (docs/ui-redesign/bc): one dark set of colours for touch (B) and a
 * second for controller mode (C), where surfaces are translucent over the cover's colour and
 * the targets are larger. Every screen reads them through [Xd]; Material components get the
 * same colours through the [ColorScheme] built from them.
 */
@Immutable
data class XdColors(
    val bg: Color,
    val s1: Color,
    val s2: Color,
    val s3: Color,
    val s4: Color,
    val sheet: Color,
    val line: Color,
    val line2: Color,
    val fg: Color,
    val fg2: Color,
    val fg3: Color,
    val acc: Color,
    val onAcc: Color,
    /** The cover's colour behind controller-mode screens. */
    val dyn: Color,
    val controller: Boolean,
) {
    val playable = Color(0xFF7BD77D)
    val ingame = Color(0xFFE8C55A)
    val intro = Color(0xFFEC9B52)
    val boots = Color(0xFFE8765C)
    val nothing = Color(0xFFE4555C)
    val none = Color(0xFF93A198)
    /** Text of an error line; red on dark is too dim for words. */
    val errText = Color(0xFFFF9EA2)
    val dangerText = Color(0xFFFFB3B5)
    /** Favourite star yellow. */
    val favorite = Color(0xFFF3CF55)
    /** Scrim behind drawers and modal sheets; strong enough for legibility over bright scenes. */
    val scrim = Color(0x99000000)
    /** Crisp edge separating floating drawers/sheets from dark scenes behind them. */
    val panelBorder = Color(0x24DCE8E1)
    /** Monospace code/TOML/log container colors. */
    val codeBg = Color(0xFF0A0E0C)
    val codeFg = Color(0xFFD7E2DB)
    /** Transient toast surface & foreground. */
    val toastBg = Color(0xF7161C19)
    val toastFg = Color(0xFFEEF4EF)
    /** A setting the core already had and the app shows now ("NOVO"). */
    val exposed = Color(0xFF80B8FF)
    /** Changed from the default (global screens). */
    val changed = Color(0xFFC7A0FF)
    val warn get() = ingame
    val ok get() = playable
    /** Corner of a cover: square-ish in touch mode, rounder on the big controller carousel. */
    val coverRadius: Dp get() = if (controller) 12.dp else 7.dp

    companion object {
        val Touch = XdColors(
            bg = Color(0xFF0F1214), s1 = Color(0xFF15191C), s2 = Color(0xFF1B2024), s3 = Color(0xFF252B30),
            s4 = Color(0xFF30373D), sheet = Color(0xFF171C1F),
            line = Color(0x16CDDCE8), line2 = Color(0x2ECDDCE8),
            // fg3 lifted from #7E8A92 -> #919FA8 so normal text stays >= 4.5:1 WCAG AA even over s3 (#252B30).
            fg = Color(0xFFEDF1F3), fg2 = Color(0xFFB7C2C9), fg3 = Color(0xFF919FA8),
            acc = Color(0xFF74D863), onAcc = Color(0xFF062A08), dyn = Color(0xFF1D4F3A), controller = false,
        )
        val Controller = XdColors(
            bg = Color(0xFF050706), s1 = Color(0x13FFFFFF), s2 = Color(0x1CFFFFFF), s3 = Color(0x29FFFFFF),
            s4 = Color(0x3BFFFFFF), sheet = Color(0xFF121715),
            line = Color(0x1CFFFFFF), line2 = Color(0x38FFFFFF),
            // fg3 lifted from 0x8F -> 0xB3 (~70% alpha) for legible metadata over cover-tinted backgrounds.
            fg = Color(0xFFF5F8F6), fg2 = Color(0xD4F5F8F6), fg3 = Color(0xB3F5F8F6),
            acc = Color(0xFF9BE37F), onAcc = Color(0xFF0A1A08), dyn = Color(0xFF1D4F3A), controller = true,
        )

        fun of(mode: InputMode) = if (mode == InputMode.CONTROLLER) Controller else Touch
    }

    /** Controller mode takes its accent from the cover: [dyn] behind, a readable [accent] on top. */
    fun withCover(dyn: Color, accent: Color): XdColors {
        var acc = accent
        if (acc.luminance() < 0.3f) acc = lerp(acc, Color.White, 0.48f)
        val darkOn = Color(0xFF0B0F0D)
        val lightOn = Color.White
        var on = if (contrastRatio(darkOn, acc) >= contrastRatio(lightOn, acc)) darkOn else lightOn
        // Ensure the accent/onAccent pair always meets WCAG AA (4.5:1) even for mid-tone covers.
        if (contrastRatio(on, acc) < 4.5f) {
            acc = if (on == darkOn) lerp(acc, Color.White, 0.25f) else lerp(acc, Color.Black, 0.25f)
            on = if (contrastRatio(darkOn, acc) >= contrastRatio(lightOn, acc)) darkOn else lightOn
        }
        return copy(dyn = dyn, acc = acc, onAcc = on)
    }

    /** A colour as it shows over [bg] (the translucent controller surfaces made opaque). */
    fun solid(c: Color): Color = c.compositeOver(bg)

    fun status(s: CompatTone): Color = when (s) {
        CompatTone.PLAYABLE -> playable
        CompatTone.INGAME -> ingame
        CompatTone.INTRO -> intro
        CompatTone.BOOTS -> boots
        CompatTone.NOTHING -> nothing
        CompatTone.NONE -> none
    }
}

/** The five ratings of the compatibility scale, plus "not rated". */
enum class CompatTone { PLAYABLE, INGAME, INTRO, BOOTS, NOTHING, NONE }

fun lerp(a: Color, b: Color, t: Float) = Color(
    red = a.red + (b.red - a.red) * t,
    green = a.green + (b.green - a.green) * t,
    blue = a.blue + (b.blue - a.blue) * t,
    alpha = a.alpha + (b.alpha - a.alpha) * t,
)

/** One family for words (Barlow), a narrower one for titles and numbers, a mono one for IDs. */
object XdFonts {
    val body = FontFamily(
        Font(R.font.barlow_regular, FontWeight.Normal),
        Font(R.font.barlow_medium, FontWeight.Medium),
        Font(R.font.barlow_semibold, FontWeight.SemiBold),
        Font(R.font.barlow_bold, FontWeight.Bold),
    )
    val display = FontFamily(
        Font(R.font.barlow_semi_condensed_semibold, FontWeight.SemiBold),
        Font(R.font.barlow_semi_condensed_bold, FontWeight.Bold),
    )
    @OptIn(androidx.compose.ui.text.ExperimentalTextApi::class)
    val mono = FontFamily(
        Font(R.font.jetbrains_mono, FontWeight.Normal, variationSettings = FontVariation.Settings(FontVariation.weight(400))),
        Font(R.font.jetbrains_mono, FontWeight.Medium, variationSettings = FontVariation.Settings(FontVariation.weight(500))),
        Font(R.font.jetbrains_mono, FontWeight.SemiBold, variationSettings = FontVariation.Settings(FontVariation.weight(600))),
    )
}

/** The text styles the screens use, named after the prototype's classes. */
object XdText {
    private fun s(family: FontFamily, size: TextUnit, weight: FontWeight, line: TextUnit = TextUnit.Unspecified,
                  spacing: TextUnit = TextUnit.Unspecified, features: String? = null) =
        TextStyle(fontFamily = family, fontSize = size, fontWeight = weight, lineHeight = line,
            letterSpacing = spacing, fontFeatureSettings = features)

    val body = s(XdFonts.body, 14.sp, FontWeight.Normal, 19.6.sp)
    val bodySm = s(XdFonts.body, 13.sp, FontWeight.Normal, 18.sp)
    val note = s(XdFonts.body, 12.5.sp, FontWeight.Normal, 17.sp)
    val small = s(XdFonts.body, 12.sp, FontWeight.Normal, 16.sp)
    val smallNum = s(XdFonts.body, 12.sp, FontWeight.Normal, 16.sp, features = "tnum")
    val tiny = s(XdFonts.body, 11.5.sp, FontWeight.Normal, 15.sp)
    val tinyNum = s(XdFonts.body, 11.5.sp, FontWeight.Normal, 15.sp, features = "tnum")
    val noteNum = s(XdFonts.body, 12.5.sp, FontWeight.Normal, 17.sp, features = "tnum")
    val label = s(XdFonts.body, 14.sp, FontWeight.SemiBold, 18.sp)
    val labelSm = s(XdFonts.body, 13.sp, FontWeight.SemiBold, 17.sp)
    val button = s(XdFonts.body, 13.5.sp, FontWeight.SemiBold, 16.sp)
    val chip = s(XdFonts.body, 12.5.sp, FontWeight.SemiBold, 15.sp)
    val eyebrow = s(XdFonts.body, 11.5.sp, FontWeight.Bold, 14.sp, 0.13.em)
    val cardHead = s(XdFonts.body, 11.5.sp, FontWeight.Bold, 14.sp, 0.1.em)
    val railLabel = s(XdFonts.body, 10.5.sp, FontWeight.SemiBold, 12.5.sp)
    val h1 = s(XdFonts.display, 21.sp, FontWeight.Bold, 22.sp)
    val h2 = s(XdFonts.display, 22.sp, FontWeight.Bold, 24.sp)
    val h2c = s(XdFonts.display, 23.sp, FontWeight.Bold, 25.sp)
    val hero = s(XdFonts.display, 34.sp, FontWeight.Bold, 35.sp)
    val heroSm = s(XdFonts.display, 26.sp, FontWeight.Bold, 27.sp)
    val sheetTitle = s(XdFonts.display, 22.sp, FontWeight.Bold, 24.sp)
    val kpi = s(XdFonts.display, 24.sp, FontWeight.Bold, 25.sp, features = "tnum")
    val blade = s(XdFonts.display, 15.5.sp, FontWeight.SemiBold, 16.sp, 0.06.em)
    val mono = s(XdFonts.mono, 11.5.sp, FontWeight.Medium, 15.sp, features = "tnum")
    val monoSm = s(XdFonts.mono, 10.5.sp, FontWeight.Medium, 13.sp, features = "tnum")
    val monoNum = s(XdFonts.mono, 11.sp, FontWeight.SemiBold, 13.sp, features = "tnum")
}

val LocalXd = compositionLocalOf { XdColors.Touch }

/** The current tokens: `Xd.colors.acc`, `Xd.controller`… */
object Xd {
    val colors: XdColors
        @Composable @ReadOnlyComposable get() = LocalXd.current
    val controller: Boolean
        @Composable @ReadOnlyComposable get() = LocalXd.current.controller
}

private fun scheme(c: XdColors): ColorScheme {
    val s1 = c.solid(c.s1)
    val s2 = c.solid(c.s2)
    val s3 = c.solid(c.s3)
    return darkColorScheme(
        primary = c.acc, onPrimary = c.onAcc,
        primaryContainer = c.acc.copy(alpha = 0.2f).compositeOver(s2), onPrimaryContainer = c.fg,
        inversePrimary = Color(0xFF107C10),
        secondary = c.fg2, onSecondary = c.bg,
        secondaryContainer = s3, onSecondaryContainer = c.fg,
        tertiary = c.exposed, onTertiary = c.bg,
        tertiaryContainer = c.exposed.copy(alpha = 0.2f).compositeOver(s2), onTertiaryContainer = c.fg,
        background = c.bg, onBackground = c.fg,
        surface = c.bg, onSurface = c.fg,
        surfaceVariant = s2, onSurfaceVariant = c.fg2,
        surfaceTint = Color.Transparent,
        inverseSurface = c.fg, inverseOnSurface = c.bg,
        error = c.errText, onError = Color(0xFF3A0508),
        errorContainer = c.nothing.copy(alpha = 0.22f).compositeOver(s2), onErrorContainer = c.dangerText,
        outline = c.solid(c.line2), outlineVariant = c.solid(c.line),
        scrim = Color.Black,
        surfaceBright = s3, surfaceDim = c.bg,
        surfaceContainerLowest = c.bg, surfaceContainerLow = s1, surfaceContainer = s1,
        surfaceContainerHigh = c.sheet, surfaceContainerHighest = s3,
    )
}

private val typography = Typography(
    displayLarge = TextStyle(fontFamily = XdFonts.display, fontWeight = FontWeight.Bold, fontSize = 48.sp, lineHeight = 50.sp),
    displayMedium = TextStyle(fontFamily = XdFonts.display, fontWeight = FontWeight.Bold, fontSize = 40.sp, lineHeight = 42.sp),
    displaySmall = TextStyle(fontFamily = XdFonts.display, fontWeight = FontWeight.Bold, fontSize = 34.sp, lineHeight = 36.sp),
    headlineLarge = TextStyle(fontFamily = XdFonts.display, fontWeight = FontWeight.Bold, fontSize = 30.sp, lineHeight = 32.sp),
    headlineMedium = TextStyle(fontFamily = XdFonts.display, fontWeight = FontWeight.Bold, fontSize = 26.sp, lineHeight = 28.sp),
    headlineSmall = TextStyle(fontFamily = XdFonts.display, fontWeight = FontWeight.Bold, fontSize = 23.sp, lineHeight = 25.sp),
    titleLarge = TextStyle(fontFamily = XdFonts.display, fontWeight = FontWeight.Bold, fontSize = 22.sp, lineHeight = 24.sp),
    titleMedium = TextStyle(fontFamily = XdFonts.body, fontWeight = FontWeight.SemiBold, fontSize = 15.sp, lineHeight = 20.sp),
    titleSmall = TextStyle(fontFamily = XdFonts.body, fontWeight = FontWeight.SemiBold, fontSize = 13.5.sp, lineHeight = 18.sp),
    bodyLarge = TextStyle(fontFamily = XdFonts.body, fontWeight = FontWeight.Normal, fontSize = 15.sp, lineHeight = 21.sp),
    bodyMedium = TextStyle(fontFamily = XdFonts.body, fontWeight = FontWeight.Normal, fontSize = 14.sp, lineHeight = 19.6.sp),
    bodySmall = TextStyle(fontFamily = XdFonts.body, fontWeight = FontWeight.Normal, fontSize = 12.5.sp, lineHeight = 17.sp),
    labelLarge = TextStyle(fontFamily = XdFonts.body, fontWeight = FontWeight.SemiBold, fontSize = 13.5.sp, lineHeight = 17.sp),
    labelMedium = TextStyle(fontFamily = XdFonts.body, fontWeight = FontWeight.SemiBold, fontSize = 12.5.sp, lineHeight = 16.sp),
    labelSmall = TextStyle(fontFamily = XdFonts.body, fontWeight = FontWeight.SemiBold, fontSize = 11.sp, lineHeight = 14.sp),
)

/**
 * Tokens for [mode], with the Material theme built from them. [colors] replaces the set (a
 * controller screen tinted by its cover, see [XdColors.withCover]).
 */
@Composable
fun XdTheme(mode: InputMode, colors: XdColors? = null, content: @Composable () -> Unit) {
    val c = colors ?: XdColors.of(mode)
    val scheme = remember(c) { scheme(c) }
    CompositionLocalProvider(LocalXd provides c, LocalInputMode provides mode) {
        MaterialTheme(colorScheme = scheme, typography = typography, content = content)
    }
}

/** Re-provides the tokens tinted by a cover (controller mode); touch mode keeps its set. */
@Composable
fun WithCoverColors(dyn: Color?, accent: Color?, content: @Composable () -> Unit) {
    val base = LocalXd.current
    if (!base.controller || dyn == null || accent == null) { content(); return }
    val tinted = remember(base, dyn, accent) { base.withCover(dyn, accent) }
    val scheme = remember(tinted) { scheme(tinted) }
    CompositionLocalProvider(LocalXd provides tinted) {
        MaterialTheme(colorScheme = scheme, typography = typography, content = content)
    }
}
