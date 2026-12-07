package xendroid.compose.core

import java.io.File
import java.nio.file.Files

/**
 * One game's shader and pipeline caches, as the core lays them out under its cache root
 * (gpu/shader_storage.h, vulkan_pipeline_cache.cc): shaders/shareable/<ID>.xsh (the guest's
 * shader microcode), shaders/shareable/<ID>.fsi|fbo.vk.xpso (pipeline descriptions) and
 * shaders/local/<ID>.vk.bin, with other drivers' copies kept aside as <ID>.<tag>.vk.bin.
 * Clearing removes only those files: they are rebuilt on the next start. The guest's own
 * cache partitions (cache0/cache1) hold game data, not shaders, and are never touched.
 */
object ShaderCaches {
    private val titlePattern = Regex("[0-9A-F]{8}")
    private val cacheFileTitle = Regex("^([0-9A-F]{8})\\.")
    /** 4 GiB soft cap across all titles' shader/pipeline caches to prevent unbounded storage growth. */
    const val DEFAULT_BUDGET_BYTES: Long = 4L * 1024L * 1024L * 1024L

    /** The core's cache root (xendroid_emu.cpp): <storage root>/cache, or Storage|cache_root,
     *  a relative one under the storage root. */
    fun cacheRoot(storageRoot: File, configured: String?): File {
        val value = configured?.trim()?.removeSurrounding("\"")?.trim().orEmpty()
        if (value.isEmpty()) return File(storageRoot, "cache")
        val path = File(value)
        return if (path.isAbsolute) path else File(storageRoot, value)
    }

    /** The title's cache files, regular files only (never a link out of the cache). */
    fun files(cacheRoot: File, titleId: String): List<File> {
        val id = titleId.uppercase()
        require(titlePattern.matches(id)) { "Invalid Title ID" }
        val shaders = File(cacheRoot, "shaders")
        return listOf("shareable", "local").flatMap { folder ->
            File(shaders, folder).listFiles().orEmpty().filter { file ->
                file.name.startsWith("$id.", ignoreCase = true) && !Files.isSymbolicLink(file.toPath()) && file.isFile
            }
        }.sortedBy { it.path }
    }

    data class Cleared(val files: Int, val bytes: Long, val failed: Int)

    fun clear(cacheRoot: File, titleId: String): Cleared {
        var removed = 0
        var bytes = 0L
        var failed = 0
        for (file in files(cacheRoot, titleId)) {
            val size = file.length()
            if (file.delete()) {
                removed++
                bytes += size
            } else {
                failed++
            }
        }
        return Cleared(removed, bytes, failed)
    }

    /**
     * Refreshes `lastModified` on all regular (non-symlink) shader/pipeline cache files for
     * [titleId] when launching it (Guard D2), so a warm cache that is only read on boot does not
     * look cold to subsequent [trimToBudget] LRU runs. Returns the number of files touched.
     */
    fun touchTitle(cacheRoot: File, titleId: String?, nowMs: Long = System.currentTimeMillis()): Int {
        val id = titleId?.uppercase()?.takeIf { titlePattern.matches(it) } ?: return 0
        var touched = 0
        for (file in files(cacheRoot, id)) {
            if (file.setLastModified(nowMs)) touched++
        }
        return touched
    }

    /**
     * Launch-time cache maintenance (Guard D2): refreshes `lastModified` on [launchTitleId]'s
     * cache files and evicts older titles to stay within [budgetBytes]. When [launchTitleId] is
     * unknown (null, malformed, or `00000000`), skips eviction altogether so the launching
     * title's own warm cache can never be evicted unprotected.
     */
    fun trimForLaunch(
        cacheRoot: File,
        launchTitleId: String?,
        budgetBytes: Long = DEFAULT_BUDGET_BYTES,
        nowMs: Long = System.currentTimeMillis(),
    ): Cleared {
        val id = launchTitleId?.trim()?.uppercase()
            ?.takeIf { titlePattern.matches(it) && it != "00000000" }
            ?: return Cleared(0, 0, 0)
        touchTitle(cacheRoot, id, nowMs)
        return trimToBudget(cacheRoot, budgetBytes, keepTitleId = id)
    }

    /**
     * Evicts the least-recently-modified titles' shader/pipeline caches until total size under
     * `<cacheRoot>/shaders/{shareable,local}` fits within [budgetBytes]. Never touches guest cache
     * partitions (`cache0`/`cache1`/`vfs_cache`), saves, symlinks, or [keepTitleId].
     */
    fun trimToBudget(cacheRoot: File, budgetBytes: Long = DEFAULT_BUDGET_BYTES, keepTitleId: String? = null): Cleared {
        if (budgetBytes < 0L) return Cleared(0, 0, 0)
        val keep = keepTitleId?.uppercase()?.takeIf { titlePattern.matches(it) }
        val shaders = File(cacheRoot, "shaders")
        val byTitle = LinkedHashMap<String, MutableList<File>>()
        for (folder in listOf("shareable", "local")) {
            for (file in File(shaders, folder).listFiles().orEmpty()) {
                if (Files.isSymbolicLink(file.toPath()) || !file.isFile) continue
                val id = cacheFileTitle.find(file.name.uppercase())?.groupValues?.get(1) ?: continue
                byTitle.getOrPut(id) { ArrayList() }.add(file)
            }
        }
        var totalBytes = byTitle.values.sumOf { group -> group.sumOf(File::length) }
        if (totalBytes <= budgetBytes) return Cleared(0, 0, 0)

        val candidates = byTitle.entries
            .filter { it.key != keep }
            .sortedBy { entry -> entry.value.maxOfOrNull(File::lastModified) ?: 0L }

        var removed = 0
        var bytes = 0L
        var failed = 0
        for ((_, group) in candidates) {
            if (totalBytes <= budgetBytes) break
            for (file in group) {
                val size = file.length()
                if (file.delete()) {
                    removed++
                    bytes += size
                    totalBytes -= size
                } else {
                    failed++
                }
            }
        }
        return Cleared(removed, bytes, failed)
    }
}
