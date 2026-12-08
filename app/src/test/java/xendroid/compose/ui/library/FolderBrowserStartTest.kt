package xendroid.compose.ui.library

import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class FolderBrowserStartTest {
    @Test fun startsAtReadableParentOrFallsBackToExistingAncestor() {
        val root = Files.createTempDirectory("xd-folders").toFile()
        try {
            val games = File(root, "Games").apply { mkdirs() }
            // Existing folder with a readable parent opens at the parent so sibling folders are visible.
            assertEquals(root.canonicalFile, folderBrowserStartFor(games.absolutePath)?.canonicalFile)
            // Missing nested folder walks up to the nearest readable ancestor.
            val gone = File(games, "Moved/Away")
            assertEquals(games.canonicalFile, folderBrowserStartFor(gone.absolutePath)?.canonicalFile)
        } finally {
            root.deleteRecursively()
        }
    }

    @Test fun stacksFooterOnlyBelow520Dp() {
        for (widthDp in listOf(360, 412, 519)) {
            assertTrue("Expected stacked footer at ${widthDp}dp", shouldStackFolderBrowserFooter(widthDp))
        }
        for (widthDp in listOf(520, 720, 900)) {
            assertFalse("Expected inline footer at ${widthDp}dp", shouldStackFolderBrowserFooter(widthDp))
        }
    }
}
