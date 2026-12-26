package com.izzy2lost.x1box

import com.izzy2lost.x1box.cloud.CloudSaves
import org.junit.Assert.*
import org.junit.Test

class FrontendSaveSyncTest {
  @Test fun onlyTheRequestedTitleIsSynced() {
    val checked = mutableListOf<String>()
    val synced = mutableListOf<String>()
    val result = FrontendSaveSync.check(
      { 0x45530001L },
      { checked += it; true },
      { synced += it; CloudSaves.Result(CloudSaves.Outcome.DOWNLOADED) },
    )
    assertEquals(FrontendSaveSync.Check.Ready, result)
    assertEquals(listOf("45530001"), checked)
    assertEquals(checked, synced)
  }

  @Test fun perTitleOptOutNeverCallsTheBackend() {
    val result = FrontendSaveSync.check(
      { 0x00000001L },
      { assertEquals("00000001", it); false },
      { throw AssertionError("Disabled title must not sync") },
    )
    assertEquals(FrontendSaveSync.Check.Ready, result)
  }

  @Test fun completedSyncOutcomesAllowTheLaunch() {
    for (outcome in listOf(CloudSaves.Outcome.UP_TO_DATE, CloudSaves.Outcome.UPLOADED,
      CloudSaves.Outcome.DOWNLOADED, CloudSaves.Outcome.NO_SAVES)) {
      assertEquals(outcome.name, FrontendSaveSync.Check.Ready,
        FrontendSaveSync.check({ 0xabcdef01L }, { true }, sync = { id ->
          assertEquals("abcdef01", id)
          CloudSaves.Result(outcome)
        }))
    }
  }

  @Test fun conflictingBusyAndDisconnectedSavesDoNotStartAGame() {
    for (outcome in listOf(CloudSaves.Outcome.CONFLICT, CloudSaves.Outcome.BUSY,
      CloudSaves.Outcome.NOT_CONNECTED)) {
      assertEquals(FrontendSaveSync.Check.Blocked(outcome),
        FrontendSaveSync.check({ 0x45530001L }, { true }, sync = { CloudSaves.Result(outcome) }))
    }
  }

  @Test fun unknownOrInvalidTitlesCannotSyncAnArbitrarySaveFolder() {
    for (title in listOf(null, 0L, -1L, 0xffffffffL, 0x100000000L)) {
      assertEquals(FrontendSaveSync.Check.UnknownTitle,
        FrontendSaveSync.check({ title },
          { throw AssertionError("Invalid title must not reach opt-in lookup") },
          { throw AssertionError("Invalid title must not reach backend") }))
    }
  }

  @Test fun metadataErrorsAndBackendErrorsRemainFailures() {
    val failure = IllegalStateException("Storage unavailable")
    val metadata = FrontendSaveSync.check({ throw failure }, { true }, sync = {
      throw AssertionError("Failed metadata must not sync")
    })
    assertSame(failure, (metadata as FrontendSaveSync.Check.Failed).error)
    val backend = FrontendSaveSync.check({ 0x45530001L }, { true }, sync = { throw failure })
    assertSame(failure, (backend as FrontendSaveSync.Check.Failed).error)
  }

  @Test fun cancellationBeforeWorkDoesNotReadTheDiscOrBackend() {
    assertEquals(FrontendSaveSync.Check.Cancelled,
      FrontendSaveSync.check(
        { throw AssertionError("Cancelled launch must not read disc") },
        { throw AssertionError("Cancelled launch must not inspect title") },
        { throw AssertionError("Cancelled launch must not sync") },
        cancelled = { true },
      ))
  }

  @Test fun cancellationDuringMetadataDoesNotSync() {
    var cancelled = false
    assertEquals(FrontendSaveSync.Check.Cancelled,
      FrontendSaveSync.check(
        { cancelled = true; 0x45530001L },
        { throw AssertionError("Cancelled launch must not inspect title") },
        { throw AssertionError("Cancelled launch must not sync") },
        cancelled = { cancelled },
      ))
  }

  @Test fun finishingADownloadAfterCancellationDoesNotAllowALaunch() {
    var cancelled = false
    assertEquals(FrontendSaveSync.Check.Cancelled,
      FrontendSaveSync.check({ 0x45530001L }, { true },
        sync = { cancelled = true; CloudSaves.Result(CloudSaves.Outcome.DOWNLOADED) },
        cancelled = { cancelled },
      ))
  }
}
