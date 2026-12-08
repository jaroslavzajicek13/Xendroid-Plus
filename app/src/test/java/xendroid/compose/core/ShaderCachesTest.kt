package xendroid.compose.core

import java.io.File
import java.nio.file.Files
import org.junit.Assert.*
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class ShaderCachesTest {
    @get:Rule val folder = TemporaryFolder()

    private fun file(root: File, path: String, bytes: Int = 10): File =
        File(root, path).apply { parentFile.mkdirs(); writeBytes(ByteArray(bytes)) }

    @Test fun theCacheRootFollowsTheCore() {
        val storage = File("/storage/emulated/0/Android/data/x/files")
        assertEquals(File(storage, "cache"), ShaderCaches.cacheRoot(storage, null))
        assertEquals(File(storage, "cache"), ShaderCaches.cacheRoot(storage, "\"\""))
        assertEquals(File(storage, "mine"), ShaderCaches.cacheRoot(storage, "\"mine\""))
        assertEquals(File("/sdcard/xcache"), ShaderCaches.cacheRoot(storage, "/sdcard/xcache"))
    }

    @Test fun clearingRemovesOnlyThisGamesShadersAndPipelines() {
        val cache = folder.newFolder("cache")
        val mine = listOf(
            file(cache, "shaders/shareable/4D5309C9.xsh", 100),
            file(cache, "shaders/shareable/4D5309C9.fbo.vk.xpso", 20),
            file(cache, "shaders/shareable/4D5309C9.fsi.vk.xpso", 30),
            file(cache, "shaders/local/4D5309C9.vk.bin", 400),
            file(cache, "shaders/local/4D5309C9.5143-44050A00-0123.vk.bin", 50),   // another driver's, kept aside
        )
        val kept = listOf(
            file(cache, "shaders/shareable/41560817.xsh"),                       // another game
            file(cache, "shaders/shareable/4D5309C9X.xsh"),                      // not this ID
            file(cache, "shaders/local/41560817.vk.bin"),
            file(folder.root, "cache0/4D5309C9/data.bin"),                       // the guest's own cache partition
        )
        File(cache, "shaders/shareable/4D5309C9.folder").mkdirs()               // a folder is not a cache file
        val outside = file(folder.root, "elsewhere/secret.bin")
        Files.createSymbolicLink(File(cache, "shaders/local/4D5309C9.link.bin").toPath(), outside.toPath())

        assertEquals(mine.sortedBy { it.path }, ShaderCaches.files(cache, "4d5309c9"))
        val cleared = ShaderCaches.clear(cache, "4D5309C9")
        assertEquals(ShaderCaches.Cleared(files = 5, bytes = 600, failed = 0), cleared)
        assertTrue(mine.none { it.exists() })
        assertTrue(kept.all { it.exists() })
        assertTrue(outside.exists())                                             // the link was not followed
        assertEquals(emptyList<File>(), ShaderCaches.files(cache, "4D5309C9"))
        assertEquals(ShaderCaches.Cleared(0, 0, 0), ShaderCaches.clear(folder.newFolder("empty"), "4D5309C9"))
    }

    @Test(expected = IllegalArgumentException::class)
    fun aTitleIdThatCouldEscapeIsRefused() {
        ShaderCaches.files(folder.root, "../../x")
    }

    @Test fun trimToBudgetEvictsOldestTitlesAndKeepsActiveAndPartitions() {
        val cache = folder.newFolder("cache_trim")
        val old1 = file(cache, "shaders/local/11111111.vk.bin", 400).apply { setLastModified(1_000L) }
        val old2 = file(cache, "shaders/shareable/11111111.xsh", 100).apply { setLastModified(1_000L) }
        val active = file(cache, "shaders/local/22222222.vk.bin", 400).apply { setLastModified(500L) }
        val recent = file(cache, "shaders/local/33333333.vk.bin", 300).apply { setLastModified(3_000L) }
        val guestPartition = file(cache, "cache0/11111111/data.bin", 500)
        val vfsCachePartition = file(cache, "vfs_cache/11111111/cache0/data.bin", 500)

        // Total shader cache = 1200 bytes; budget = 800 bytes -> must evict 11111111 (500 bytes),
        // keeping 22222222 (active keepTitleId even though oldest) and 33333333 (recent).
        val trimmed = ShaderCaches.trimToBudget(cache, budgetBytes = 800L, keepTitleId = "22222222")
        assertEquals(ShaderCaches.Cleared(files = 2, bytes = 500, failed = 0), trimmed)
        assertFalse(old1.exists())
        assertFalse(old2.exists())
        assertTrue(active.exists())
        assertTrue(recent.exists())
        assertTrue(guestPartition.exists())
        assertTrue(vfsCachePartition.exists())

        // Already under budget -> no-op.
        assertEquals(ShaderCaches.Cleared(0, 0, 0), ShaderCaches.trimToBudget(cache, budgetBytes = 800L, keepTitleId = "22222222"))
    }

    @Test fun touchTitleRefreshesMtimeSoWarmTitleSurvivesLaterTrim() {
        val cache = folder.newFolder("cache_touch")
        val warm1 = file(cache, "shaders/local/AAAAAAAA.vk.bin", 300).apply { setLastModified(1_000L) }
        val warm2 = file(cache, "shaders/shareable/AAAAAAAA.xsh", 100).apply { setLastModified(1_000L) }
        val colder = file(cache, "shaders/local/BBBBBBBB.vk.bin", 400).apply { setLastModified(2_000L) }
        val launching = file(cache, "shaders/local/CCCCCCCC.vk.bin", 400).apply { setLastModified(3_000L) }

        // Guard D2: launching AAAAAAAA refreshes its mtime (even though it only reads shaders),
        // making it more recent than BBBBBBBB.
        assertEquals(2, ShaderCaches.touchTitle(cache, "aaaaaaaa", nowMs = 5_000L))
        assertEquals(5_000L, warm1.lastModified())
        assertEquals(5_000L, warm2.lastModified())

        // Later launch of CCCCCCCC with budget = 800 bytes (total = 1200) must evict BBBBBBBB
        // (mtime 2_000) instead of the warm AAAAAAAA (mtime 5_000).
        val trimmed = ShaderCaches.trimToBudget(cache, budgetBytes = 800L, keepTitleId = "CCCCCCCC")
        assertEquals(ShaderCaches.Cleared(files = 1, bytes = 400, failed = 0), trimmed)
        assertFalse(colder.exists())
        assertTrue(warm1.exists())
        assertTrue(warm2.exists())
        assertTrue(launching.exists())

        // Null / malformed / traversal title IDs are ignored safely.
        assertEquals(0, ShaderCaches.touchTitle(cache, null, nowMs = 6_000L))
        assertEquals(0, ShaderCaches.touchTitle(cache, "../../etc", nowMs = 6_000L))
    }

    @Test fun trimForLaunchSkipsEvictionWhenTitleIdIsUnknownOrZero() {
        val cache = folder.newFolder("cache_launch_guard")
        val a = file(cache, "shaders/local/11111111.vk.bin", 600).apply { setLastModified(1_000L) }
        val b = file(cache, "shaders/local/22222222.vk.bin", 600).apply { setLastModified(500L) }

        // Over budget (1200 > 800), but launching title is unknown or 00000000: must NOT evict.
        assertEquals(ShaderCaches.Cleared(0, 0, 0), ShaderCaches.trimForLaunch(cache, null, budgetBytes = 800L))
        assertEquals(ShaderCaches.Cleared(0, 0, 0), ShaderCaches.trimForLaunch(cache, "", budgetBytes = 800L))
        assertEquals(ShaderCaches.Cleared(0, 0, 0), ShaderCaches.trimForLaunch(cache, "00000000", budgetBytes = 800L))
        assertTrue(a.exists())
        assertTrue(b.exists())

        // Once the launching title is known, it is touched and protected while older titles are trimmed.
        val trimmed = ShaderCaches.trimForLaunch(cache, "22222222", budgetBytes = 800L, nowMs = 9_000L)
        assertEquals(ShaderCaches.Cleared(files = 1, bytes = 600, failed = 0), trimmed)
        assertFalse(a.exists())
        assertTrue(b.exists())
        assertEquals(9_000L, b.lastModified())
    }

    @Test fun lowercaseCacheFilenamesAreMatchedTouchedAndCleared() {
        val cache = folder.newFolder("cache_lowercase")
        val lowerLocal = file(cache, "shaders/local/4d5309c9.vk.bin", 250).apply { setLastModified(1_000L) }
        val lowerShare = file(cache, "shaders/shareable/4d5309c9.xsh", 150).apply { setLastModified(1_000L) }

        assertEquals(listOf(lowerLocal, lowerShare).sortedBy { it.path }, ShaderCaches.files(cache, "4D5309C9"))
        assertEquals(2, ShaderCaches.touchTitle(cache, "4D5309C9", nowMs = 7_000L))
        assertEquals(7_000L, lowerLocal.lastModified())
        assertEquals(7_000L, lowerShare.lastModified())
        assertEquals(ShaderCaches.Cleared(files = 2, bytes = 400, failed = 0), ShaderCaches.clear(cache, "4D5309C9"))
        assertFalse(lowerLocal.exists())
        assertFalse(lowerShare.exists())
    }
}
