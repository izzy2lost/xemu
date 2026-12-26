package com.izzy2lost.x1box

import com.izzy2lost.x1box.cloud.CloudSaves
import java.util.Locale

/** The same per-title opt-in as the library, before either frontend-launched core starts. */
internal object FrontendSaveSync {
  sealed interface Check {
    data object Ready : Check
    data object UnknownTitle : Check
    data object Cancelled : Check
    data class Blocked(val outcome: CloudSaves.Outcome) : Check
    data class Failed(val error: Exception) : Check
  }

  fun check(
    resolveTitle: () -> Long?,
    titleEnabled: (String) -> Boolean,
    sync: (String) -> CloudSaves.Result,
    cancelled: () -> Boolean = { false },
  ): Check {
    return try {
      if (cancelled()) return Check.Cancelled
      val title = resolveTitle()?.takeIf { it in 1L until 0xffffffffL }
      if (cancelled()) {
        Check.Cancelled
      } else if (title == null) {
        Check.UnknownTitle
      } else {
        val id = String.format(Locale.ROOT, "%08x", title)
        if (!titleEnabled(id)) {
          Check.Ready
        } else {
          val result = sync(id)
          if (cancelled()) Check.Cancelled else when (result.outcome) {
            CloudSaves.Outcome.UP_TO_DATE,
            CloudSaves.Outcome.UPLOADED,
            CloudSaves.Outcome.DOWNLOADED,
            CloudSaves.Outcome.NO_SAVES -> Check.Ready
            else -> Check.Blocked(result.outcome)
          }
        }
      }
    } catch (error: Exception) {
      Check.Failed(error)
    }
  }
}
