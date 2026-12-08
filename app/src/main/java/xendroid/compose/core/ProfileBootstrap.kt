package xendroid.compose.core

import android.content.Context
import android.util.Log
import xendroid.compose.archive.ContentLease
import xendroid.compose.settings.ConfigStore
import xendroid.compose.settings.Setting
import xendroid.compose.settings.SettingsSchema

object ProfileBootstrap {
    private const val DEFAULT_GAMERTAG = "XenDroid"

    @Volatile private var ensured = false

    fun ensureDefaultProfile(appContext: Context) {
        if (ensured) return
        val emu = EmulatorRuntime.emulator ?: return
        val root = ContentPaths.contentRoot().absolutePath
        if (emu.list_profiles(root)?.isNotEmpty() == true) { ensured = true; return }
        // Same storage lease as every other profile/save mutation: a running game or a
        // backup/restore owns the content tree. Retry on a later library visit.
        runCatching {
            StorageAccess.acquire().use { lease ->
                ensureDefaultProfileUnderLease(
                    lease = lease,
                    hasProfiles = { emu.list_profiles(root)?.isNotEmpty() == true },
                    createProfile = { tag, lang, country -> emu.create_profile(root, tag, lang, country) },
                    saveSlot0Xuid = { xuid -> persistSlot0Xuid(appContext, xuid) },
                )
            }
        }.onFailure {
            Log.w("ProfileBootstrap", "Default profile not created now", it)
            ensured = runCatching { emu.list_profiles(root)?.isNotEmpty() == true }.getOrDefault(false)
        }
    }

    /**
     * Ensures a default profile exists while the caller already holds [lease] (for example
     * [EmulatorSession.prepareStorage] in `:emu`). Reuses [lease] without acquiring a nested
     * lock and never closes it.
     */
    fun ensureDefaultProfile(appContext: Context, lease: ContentLease) {
        if (ensured) return
        val emu = EmulatorRuntime.emulator ?: return
        val root = ContentPaths.contentRoot().absolutePath
        ensureDefaultProfileUnderLease(
            lease = lease,
            hasProfiles = { emu.list_profiles(root)?.isNotEmpty() == true },
            createProfile = { tag, lang, country -> emu.create_profile(root, tag, lang, country) },
            saveSlot0Xuid = { xuid -> persistSlot0Xuid(appContext, xuid) },
        )
    }

    internal fun ensureDefaultProfileUnderLease(
        lease: ContentLease,
        hasProfiles: () -> Boolean,
        createProfile: (gamertag: String, language: Int, country: Int) -> String?,
        saveSlot0Xuid: (String) -> Unit,
    ): Boolean {
        check(lease.root.isDirectory) { "Storage lease directory unavailable" }
        if (ensured) return false
        if (hasProfiles()) {
            ensured = true
            return false
        }
        val xuid = runCatching {
            createProfile(DEFAULT_GAMERTAG, defaultLanguage(), defaultCountry())
        }.onFailure { Log.w("ProfileBootstrap", "Default profile not created now", it) }
            .getOrNull()
        if (xuid.isNullOrBlank()) {
            ensured = runCatching { hasProfiles() }.getOrDefault(false)
            return false
        }
        saveSlot0Xuid(xuid.uppercase())
        ensured = true
        return true
    }

    internal fun resetForTest() {
        ensured = false
    }

    private fun persistSlot0Xuid(appContext: Context, xuid: String) {
        ConfigStore(appContext).editLiveConfig { h ->
            h.putString("Profiles", "logged_profile_slot_0_xuid", xuid.uppercase())
        }
    }

    // A cvar's toml section can move, which changes its schema key; fall back
    // rather than hard-cast.
    private fun defaultLanguage() =
        (SettingsSchema.byKey["Console|user_language"] as? Setting.ListChoice)
            ?.default?.toIntOrNull() ?: 1   // en

    private fun defaultCountry() =
        (SettingsSchema.byKey["Console|user_country"] as? Setting.ListChoice)
            ?.default?.toIntOrNull() ?: 103 // United States
}
