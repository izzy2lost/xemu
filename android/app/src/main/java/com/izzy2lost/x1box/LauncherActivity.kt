package com.izzy2lost.x1box

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.widget.Toast
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.izzy2lost.x1box.cloud.CloudSaves
import java.io.File

class LauncherActivity : Activity() {
  companion object {
    private const val TAG = "LauncherActivity"
  }

  private var frontendLaunchPending = false
  @Volatile private var frontendLaunchCancelled = false

  override fun onCreate(savedInstanceState: Bundle?) {
    super.onCreate(savedInstanceState)
    DebugLog.initialize(this)
    OrientationLocker(this).enable()

    /* Runs here, not only in Settings, so existing installs get it even if
     * the user never opens the settings screen. */
    SettingsActivity.applyDrawReorderOffMigration(this)

    val prefs = getSharedPreferences("x1box_prefs", MODE_PRIVATE)
    var setupComplete = prefs.getBoolean("setup_complete", false)
    val mcpxUriStr = prefs.getString("mcpxUri", null)
    val flashUriStr = prefs.getString("flashUri", null)
    val hddUriStr = prefs.getString("hddUri", null)
    val dvdUriStr = prefs.getString("dvdUri", null)
    val gamesFolderUriStr = prefs.getString("gamesFolderUri", null)
    val mcpxPath = prefs.getString("mcpxPath", null)
    val flashPath = prefs.getString("flashPath", null)
    val hddPath = prefs.getString("hddPath", null)
    val dvdPath = prefs.getString("dvdPath", null)

    val mcpxUri = mcpxUriStr?.let(Uri::parse)
    val flashUri = flashUriStr?.let(Uri::parse)
    val hddUri = hddUriStr?.let(Uri::parse)
    val dvdUri = dvdUriStr?.let(Uri::parse)
    val gamesFolderUri = gamesFolderUriStr?.let(Uri::parse)
    val frontendLaunch = FrontendLaunchHelper.resolve(this, intent, gamesFolderUri)

    val hasMcpx = hasLocalFile(mcpxPath) || (mcpxUri != null && hasPersistedReadPermission(mcpxUri))
    val hasFlash = hasLocalFile(flashPath) || (flashUri != null && hasPersistedReadPermission(flashUri))
    val hasHdd = hasLocalFile(hddPath) || (hddUri != null && hasPersistedReadPermission(hddUri))
    val hasDvd = hasLocalFile(dvdPath) || (dvdUri != null && hasPersistedReadPermission(dvdUri))
    val hasGamesFolder = gamesFolderUri != null && hasPersistedReadPermission(gamesFolderUri)
    // Only xemu boots the MCPX ROM, flash and hard disk; the hakuX core needs none of them.
    val hasXemuFiles = hasMcpx && hasFlash && hasHdd
    val needsXemuFiles = HakuxLaunch.globalCore(prefs) == HakuxLaunch.CORE_XEMU

    val editor = prefs.edit()
    var clearedCore = false
    var clearedOptional = false
    if (!hasMcpx && mcpxUriStr != null) {
      editor.remove("mcpxUri")
      clearedCore = true
    }
    if (!hasFlash && flashUriStr != null) {
      editor.remove("flashUri")
      clearedCore = true
    }
    if (!hasHdd && hddUriStr != null) {
      editor.remove("hddUri")
      clearedCore = true
    }
    if (!hasDvd && dvdUriStr != null) {
      editor.remove("dvdUri")
      clearedOptional = true
    }
    if (!hasMcpx && mcpxPath != null) {
      editor.remove("mcpxPath")
      clearedCore = true
    }
    if (!hasFlash && flashPath != null) {
      editor.remove("flashPath")
      clearedCore = true
    }
    if (!hasHdd && hddPath != null) {
      editor.remove("hddPath")
      clearedCore = true
    }
    if (!hasDvd && dvdPath != null) {
      editor.remove("dvdPath")
      clearedOptional = true
    }
    if (!hasGamesFolder && gamesFolderUriStr != null) {
      editor.remove("gamesFolderUri")
      clearedCore = true
    }
    if (clearedCore) {
      setupComplete = false
      editor.putBoolean("setup_complete", false)
      editor.putBoolean("skip_game_picker", false)
      editor.apply()
    } else if (clearedOptional) {
      editor.apply()
    }

    if (frontendLaunch != null) {
      if (frontendLaunch.dvdUri != null) {
        FrontendLaunchHelper.persistReadPermission(this, intent, frontendLaunch.dvdUri)
      }
      // MainActivity runs in :xemu, so launch data must be flushed before
      // handing off to the emulator process.
      val launchEditor = prefs.edit()
      launchEditor.putBoolean("skip_game_picker", false)
      if (frontendLaunch.relativePath != null) {
        launchEditor.putString(HakuxLaunch.PREF_LAST_GAME, frontendLaunch.relativePath)
      } else {
        launchEditor.remove(HakuxLaunch.PREF_LAST_GAME)
      }
      PerGameSettingsManager.applyRuntimeOverridesToEditor(
        context = this,
        editor = launchEditor,
        relativePath = frontendLaunch.relativePath,
      )
      when {
        frontendLaunch.dvdUri != null -> {
          launchEditor.putString("dvdUri", frontendLaunch.dvdUri.toString())
          launchEditor.remove("dvdPath")
        }
        frontendLaunch.dvdPath != null -> {
          launchEditor.putString("dvdPath", frontendLaunch.dvdPath)
          launchEditor.remove("dvdUri")
        }
      }
      launchEditor.commit()

      // The game's core, as from the library (GameLibraryActivity.startGame).
      val hakuxDisc = HakuxLaunch.discUri(frontendLaunch.dvdUri?.toString(), frontendLaunch.dvdPath)
      val useHakux = hakuxDisc != null && HakuxLaunch.selectedCore(this) == HakuxLaunch.CORE_HAKUX
      if (useHakux || hasXemuFiles) {
        prepareFrontendLaunch(frontendLaunch) {
          launchFrontendGame(frontendLaunch, if (useHakux) hakuxDisc else null)
        }
        return
      }

      DebugLog.i(TAG) { "Frontend launch queued, but xemu's files are missing" }
      Toast.makeText(this, R.string.xemu_files_required, Toast.LENGTH_LONG).show()
    } else if (hasExternalLaunchPayload(intent)) {
      DebugLog.w(TAG) { "Frontend intent received but no accessible game target was resolved" }
      Toast.makeText(this, R.string.frontend_launch_unresolved, Toast.LENGTH_LONG).show()
    }

    val needsSetup = !setupComplete || !hasGamesFolder || (needsXemuFiles && !hasXemuFiles)
    val next = if (needsSetup) SetupWizardActivity::class.java else GameLibraryActivity::class.java

    startActivity(Intent(this, next))
    finish()
  }

  /** Do the enabled title's check off the UI thread, before either core sees its saves. */
  private fun prepareFrontendLaunch(target: FrontendLaunchHelper.LaunchTarget, launch: () -> Unit) {
    frontendLaunchPending = true
    frontendLaunchCancelled = false
    if (!CloudSaves.syncBeforeFrontendLaunch(this) || !CloudSaves.isConnected(this) ||
      CloudSaves.enabledTitles(this).isEmpty()) {
      launch()
      return
    }

    Toast.makeText(this, R.string.cloud_saves_checking, Toast.LENGTH_SHORT).show()
    Thread({
      var check = FrontendSaveSync.check(
        resolveTitle = {
          val uri = target.dvdUri ?: target.dvdPath?.let { Uri.fromFile(File(it)) }
          uri?.let { XbeMetadataReader.read(this, it, icon = false)?.titleId }
        },
        titleEnabled = { CloudSaves.isEnabled(this, it) },
        sync = { CloudSaves.sync(this, it) },
        cancelled = { frontendLaunchCancelled },
      )
      if (check == FrontendSaveSync.Check.Ready && !frontendLaunchCancelled) {
        // Freeze background writes only once the check succeeded and a core will start.
        // Passing no title avoids running the completed check a second time.
        try {
          CloudSaves.beforeLaunch(this, null)
        } catch (error: Exception) {
          check = FrontendSaveSync.Check.Failed(error)
        }
      }
      runOnUiThread {
        if (isFinishing || isDestroyed || frontendLaunchCancelled) return@runOnUiThread
        if (check == FrontendSaveSync.Check.Ready) {
          launch()
        } else {
          frontendLaunchPending = false
          showFrontendSyncProblem(check) { prepareFrontendLaunch(target, launch) }
        }
      }
    }, "x1box frontend cloud saves").start()
  }

  private fun showFrontendSyncProblem(check: FrontendSaveSync.Check, retry: () -> Unit) {
    val message = when (check) {
      FrontendSaveSync.Check.UnknownTitle -> getString(R.string.cloud_saves_frontend_unknown)
      is FrontendSaveSync.Check.Failed -> getString(R.string.cloud_saves_sync_failed,
        check.error.message ?: check.error.javaClass.simpleName)
      is FrontendSaveSync.Check.Blocked -> getString(when (check.outcome) {
        CloudSaves.Outcome.CONFLICT -> R.string.cloud_saves_frontend_conflict
        CloudSaves.Outcome.BUSY -> R.string.cloud_saves_frontend_busy
        else -> R.string.cloud_saves_frontend_disconnected
      })
      FrontendSaveSync.Check.Ready, FrontendSaveSync.Check.Cancelled -> return
    }
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.cloud_saves_frontend_not_ready)
      .setMessage(message)
      .setPositiveButton(R.string.cloud_saves_frontend_retry) { _, _ -> retry() }
      .setNeutralButton(R.string.cloud_saves_button) { _, _ ->
        startActivity(Intent(this, SaveManagerActivity::class.java))
        finish()
      }
      .setNegativeButton(android.R.string.cancel) { _, _ -> finish() }
      .setOnCancelListener { finish() }
      .show()
  }

  private fun launchFrontendGame(target: FrontendLaunchHelper.LaunchTarget, hakuxDisc: String?) {
    if (isFinishing || isDestroyed || frontendLaunchCancelled) return
    if (hakuxDisc != null) {
      DebugLog.i(TAG) { "Frontend launch resolved via ${target.source} (hakuX)" }
      HakuxHddSync.async({ HakuxHddSync.exportBeforeRun(this) }) { ok ->
        runOnUiThread {
          if (isFinishing || isDestroyed || frontendLaunchCancelled) return@runOnUiThread
          if (!ok) Toast.makeText(this, R.string.hakux_sync_failed, Toast.LENGTH_LONG).show()
          frontendLaunchPending = false
          HakuxLaunch.launch(this, hakuxDisc)
        }
      }
    } else {
      DebugLog.i(TAG) { "Frontend launch resolved via ${target.source}" }
      fun startXemu() {
        if (isFinishing || isDestroyed || frontendLaunchCancelled) return
        frontendLaunchPending = false
        EmulationProcessHandoff.launch(this, Intent(this, MainActivity::class.java))
      }
      if (HakuxHddSync.pending(this)) {
        HakuxHddSync.async({ HakuxHddSync.importAfterRun(this) }) { runOnUiThread { startXemu() } }
      } else {
        startXemu()
      }
    }
  }

  override fun onStop() {
    super.onStop()
    if (frontendLaunchPending) {
      frontendLaunchCancelled = true
      // A download may finish safely, but returning Home must not start a game later.
      if (!isChangingConfigurations) finish()
    }
  }

  private fun hasPersistedReadPermission(uri: Uri): Boolean {
    return contentResolver.persistedUriPermissions.any { perm ->
      perm.uri == uri && perm.isReadPermission
    }
  }

  private fun hasLocalFile(path: String?): Boolean {
    return path != null && File(path).isFile
  }

  private fun hasExternalLaunchPayload(intent: Intent?): Boolean {
    if (intent == null) {
      return false
    }
    if (intent.data != null || intent.clipData != null) {
      return true
    }
    return sequenceOf(
      Intent.EXTRA_STREAM,
      "rom",
      "ROM",
      "path",
      "PATH",
      "file",
      "FILE",
      "filename",
      "FILENAME",
      "romPath",
      "ROM_PATH",
      "uri",
      "URI",
    ).any { key -> intent.hasExtra(key) }
  }
}
