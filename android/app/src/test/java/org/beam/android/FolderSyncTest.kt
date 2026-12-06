package org.beam.android

import org.junit.Assert.assertEquals
import org.junit.Test

class FolderSyncTest {
  @Test
  fun comparesIncomingCurrentAndLastVerifiedVersions() {
    assertEquals(1, folderSyncDecision("mac", null, null))
    assertEquals(2, folderSyncDecision("mac", "baseline", "baseline"))
    assertEquals(3, folderSyncDecision("same", "same", null))
    assertEquals(4, folderSyncDecision("mac", "android", null))
    assertEquals(4, folderSyncDecision("mac", "android", "baseline"))
    assertEquals(4, folderSyncDecision("mac", null, "baseline"))
  }
}
