package xendroid.compose.core

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import xendroid.compose.archive.ContentBusyException
import xendroid.compose.archive.ContentLease

class ProfileBootstrapTest {
    @get:Rule val temp = TemporaryFolder()

    @Before fun setUp() {
        ProfileBootstrap.resetForTest()
    }

    @After fun tearDown() {
        ProfileBootstrap.resetForTest()
    }

    @Test fun reusesExistingContentLeaseWithoutNestingAndPersistsUppercasedXuid() {
        val leaseDir = temp.newFolder("storage-lease")
        var createCalls = 0
        var savedXuid: String? = null

        ContentLease.acquire(leaseDir).use { lease ->
            val created = ProfileBootstrap.ensureDefaultProfileUnderLease(
                lease = lease,
                hasProfiles = { false },
                createProfile = { gamertag, _, _ ->
                    createCalls++
                    assertEquals("XenDroid", gamertag)
                    "e000000000000001"
                },
                saveSlot0Xuid = { savedXuid = it },
            )
            assertTrue(created)
            assertEquals(1, createCalls)
            assertEquals("E000000000000001", savedXuid)

            // Caller's lease must still be open (never closed by ProfileBootstrap).
            val secondAcquire = runCatching { ContentLease.acquire(leaseDir) }
            assertTrue(secondAcquire.exceptionOrNull() is ContentBusyException)

            // Subsequent call is cached as ensured and does not re-create.
            val again = ProfileBootstrap.ensureDefaultProfileUnderLease(
                lease = lease,
                hasProfiles = { false },
                createProfile = { _, _, _ ->
                    createCalls++
                    "e000000000000002"
                },
                saveSlot0Xuid = { savedXuid = it },
            )
            assertFalse(again)
            assertEquals(1, createCalls)
            assertEquals("E000000000000001", savedXuid)
        }
    }

    @Test fun skipsCreationWhenProfileAlreadyExistsUnderLease() {
        val leaseDir = temp.newFolder("storage-lease-existing")
        var listCalls = 0
        var createCalls = 0
        var savedXuid: String? = null

        ContentLease.acquire(leaseDir).use { lease ->
            val created = ProfileBootstrap.ensureDefaultProfileUnderLease(
                lease = lease,
                hasProfiles = {
                    listCalls++
                    true
                },
                createProfile = { _, _, _ ->
                    createCalls++
                    "e000000000000001"
                },
                saveSlot0Xuid = { savedXuid = it },
            )
            assertFalse(created)
            assertEquals(1, listCalls)
            assertEquals(0, createCalls)
            assertNull(savedXuid)

            // Cached as ensured once existing profile was seen.
            ProfileBootstrap.ensureDefaultProfileUnderLease(
                lease = lease,
                hasProfiles = {
                    listCalls++
                    false
                },
                createProfile = { _, _, _ ->
                    createCalls++
                    "e000000000000002"
                },
                saveSlot0Xuid = { savedXuid = it },
            )
            assertEquals(1, listCalls)
            assertEquals(0, createCalls)
        }
    }

    @Test fun nullCreateResultLeavesBootstrapRetryableWhenNoProfileExists() {
        val leaseDir = temp.newFolder("storage-lease-retry")
        var createCalls = 0
        var savedXuid: String? = null

        ContentLease.acquire(leaseDir).use { lease ->
            val first = ProfileBootstrap.ensureDefaultProfileUnderLease(
                lease = lease,
                hasProfiles = { false },
                createProfile = { _, _, _ ->
                    createCalls++
                    null
                },
                saveSlot0Xuid = { savedXuid = it },
            )
            assertFalse(first)
            assertEquals(1, createCalls)
            assertNull(savedXuid)

            val second = ProfileBootstrap.ensureDefaultProfileUnderLease(
                lease = lease,
                hasProfiles = { false },
                createProfile = { _, _, _ ->
                    createCalls++
                    "e000000000000009"
                },
                saveSlot0Xuid = { savedXuid = it },
            )
            assertTrue(second)
            assertEquals(2, createCalls)
            assertEquals("E000000000000009", savedXuid)
        }
    }
}
