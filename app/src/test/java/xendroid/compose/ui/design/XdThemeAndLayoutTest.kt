package xendroid.compose.ui.design

import androidx.compose.ui.graphics.Color
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class XdThemeAndLayoutTest {

    @Test
    fun touchPaletteMeetsWcagAaContrastAcrossSurfaces() {
        val c = XdColors.Touch
        val surfaces = listOf("bg" to c.bg, "s1" to c.s1, "s2" to c.s2, "s3" to c.s3, "sheet" to c.sheet)
        for ((name, bg) in surfaces) {
            assertTrue("fg on $name", contrastRatio(c.fg, bg) >= 4.5f)
            assertTrue("fg2 on $name", contrastRatio(c.fg2, bg) >= 4.5f)
            assertTrue("fg3 on $name (${contrastRatio(c.fg3, bg)})", contrastRatio(c.fg3, bg) >= 4.5f)
            assertTrue("acc on $name", contrastRatio(c.acc, bg) >= 4.5f)
            assertTrue("errText on $name", contrastRatio(c.errText, bg) >= 4.5f)
            assertTrue("dangerText on $name", contrastRatio(c.dangerText, bg) >= 4.5f)
            assertTrue("changed on $name", contrastRatio(c.changed, bg) >= 4.5f)
            assertTrue("exposed on $name", contrastRatio(c.exposed, bg) >= 4.5f)
            assertTrue("none on $name", contrastRatio(c.none, bg) >= 4.5f)
        }
        assertTrue("onAcc on acc", contrastRatio(c.onAcc, c.acc) >= 4.5f)
        assertTrue("toastFg on toastBg", contrastRatio(c.toastFg, c.toastBg) >= 4.5f)
        assertTrue("codeFg on codeBg", contrastRatio(c.codeFg, c.codeBg) >= 4.5f)
    }

    @Test
    fun controllerPaletteAndCoverTintsKeepReadableContrast() {
        val c = XdColors.Controller
        assertTrue("controller fg on bg", contrastRatio(c.fg, c.bg) >= 4.5f)
        assertTrue("controller fg2 on bg", contrastRatio(c.fg2, c.bg) >= 4.5f)
        assertTrue("controller fg3 on bg", contrastRatio(c.fg3, c.bg) >= 4.5f)
        assertTrue("controller fg3 on sheet", contrastRatio(c.fg3, c.sheet) >= 4.5f)
        assertTrue("controller onAcc on acc", contrastRatio(c.onAcc, c.acc) >= 4.5f)

        val testCovers = listOf(
            Color(0xFF0A0A0A),
            Color(0xFF1D4F3A),
            Color(0xFF0055FF),
            Color(0xFFCC2222),
            Color(0xFFE0B015),
            Color(0xFF8844AA),
            Color(0xFF00AAAA),
            Color(0xFFFF6600),
            Color(0xFF777777),
            Color(0xFFFFFFFF),
        )
        for (accent in testCovers) {
            val tinted = c.withCover(dyn = Color(0xFF14201B), accent = accent)
            val ratio = contrastRatio(tinted.onAcc, tinted.acc)
            assertTrue("withCover($accent) contrast=$ratio", ratio >= 4.5f)
        }
    }

    @Test
    fun numericTypographyStylesEnableTabularFigures() {
        val numericStyles = listOf(
            XdText.kpi,
            XdText.mono,
            XdText.monoSm,
            XdText.monoNum,
            XdText.smallNum,
            XdText.tinyNum,
            XdText.noteNum,
        )
        for (style in numericStyles) {
            assertEquals("tnum", style.fontFeatureSettings)
        }
    }

    @Test
    fun drawerAndSidebarWidthsAdaptAndPreserveScrimDismissalTarget() {
        val widths = listOf(360f, 412f, 640f, 800f, 924f, 1280f)
        for (w in widths) {
            val guideW = XdLayout.guideDrawerWidthDp(w)
            assertTrue("guide width $guideW must leave scrim on $w", guideW <= w - 48f)
            assertTrue("guide width $guideW capped at 340", guideW <= 340f)

            for (ctrl in listOf(false, true)) {
                val menuW = XdLayout.inGameDrawerWidthDp(w, controller = ctrl)
                assertTrue("in-game width $menuW must leave >= 56dp scrim on $w", menuW <= w - 56f)
                assertTrue("in-game width $menuW capped", menuW <= if (ctrl) 648f else 608f)
            }
        }

        // Verify landscape phones (e.g. 2772x1280 @ 3x = 924dp) and tablets scale cleanly.
        assertTrue(XdLayout.sectionSidebarWidthDp(640f) <= XdLayout.sectionSidebarWidthDp(924f))
        assertTrue(XdLayout.sectionSidebarWidthDp(924f) <= XdLayout.sectionSidebarWidthDp(1280f))
        assertTrue(XdLayout.controllerSidebarWidthDp(720f) <= XdLayout.controllerSidebarWidthDp(1280f))
        assertTrue(XdLayout.detailPanelWidthDp(720f) <= XdLayout.detailPanelWidthDp(1280f))

        // Portrait phones stack wide segmented/select sheet options; landscape keeps them inline.
        assertTrue(XdLayout.shouldStackOptionRow(360f))
        assertTrue(XdLayout.shouldStackOptionRow(412f))
        assertFalse(XdLayout.shouldStackOptionRow(440f))
        assertFalse(XdLayout.shouldStackOptionRow(640f))
    }
}
