package com.izzy2lost.x1box.cloud

import android.app.job.JobInfo
import android.app.job.JobParameters
import android.app.job.JobScheduler
import android.app.job.JobService
import android.content.ComponentName
import android.content.Context
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Syncs every game with cloud sync on once the network is there, retrying with backoff while
 * a game is still running or the server can't be reached. Scheduled when a game ends (the
 * library comes back) and when sync is turned on for a game.
 */
class CloudSaveJob : JobService() {
  private var active: AtomicBoolean? = null

  override fun onStartJob(params: JobParameters): Boolean {
    val running = AtomicBoolean(true)
    active = running
    val states = params.jobId == STATES_JOB_ID
    Thread({
      val complete = if (states) {
        CloudStates.sync(this) { running.get() }.complete
      } else {
        CloudSaves.syncAll(this) { running.get() }
      }
      if (running.getAndSet(false)) jobFinished(params, !complete)
    }, if (states) "x1box cloud states" else "x1box cloud saves").start()
    return true
  }

  override fun onStopJob(params: JobParameters): Boolean {
    active?.set(false)
    return true
  }

  companion object {
    private const val JOB_ID = 0x78316373   /* "x1cs" */
    /* hakuX savestates (CloudStates): tens of MB each, so on an unmetered network only */
    private const val STATES_JOB_ID = 0x78317374   /* "x1st" */

    fun schedule(context: Context) {
      if (!CloudSaves.isConnected(context)) return
      val scheduler = context.getSystemService(JobScheduler::class.java) ?: return
      if (CloudStates.isAuto(context)) {
        runCatching {
          scheduler.schedule(
            JobInfo.Builder(STATES_JOB_ID, ComponentName(context, CloudSaveJob::class.java))
              .setRequiredNetworkType(JobInfo.NETWORK_TYPE_UNMETERED)
              .setMinimumLatency(5000)
              .setBackoffCriteria(60_000, JobInfo.BACKOFF_POLICY_EXPONENTIAL)
              .setPersisted(true)
              .build(),
          )
        }.onFailure { android.util.Log.w("CloudSaveJob", "can't schedule the cloud states job", it) }
      }
      if (CloudSaves.enabledTitles(context).isEmpty()) return
      /* a scheduling problem must never take the library or the save manager down with it */
      runCatching {
        scheduler.schedule(
          JobInfo.Builder(JOB_ID, ComponentName(context, CloudSaveJob::class.java))
            .setRequiredNetworkType(JobInfo.NETWORK_TYPE_ANY)
            .setMinimumLatency(3000)
            .setBackoffCriteria(30_000, JobInfo.BACKOFF_POLICY_EXPONENTIAL)
            .setPersisted(true)
            .build(),
        )
      }.onFailure { android.util.Log.w("CloudSaveJob", "can't schedule the cloud saves job", it) }
    }
  }
}
