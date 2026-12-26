package com.izzy2lost.x1box

import android.content.Intent
import android.net.Uri
import android.text.InputType
import android.widget.EditText
import com.google.android.material.materialswitch.MaterialSwitch
import androidx.activity.result.IntentSenderRequest
import com.google.android.gms.auth.api.identity.AuthorizationResult
import com.google.android.gms.auth.api.identity.Identity
import com.google.android.gms.common.api.ApiException
import com.izzy2lost.x1box.cloud.CloudSaves
import com.izzy2lost.x1box.cloud.CloudStates
import com.izzy2lost.x1box.cloud.GoogleDrive
import android.os.Bundle
import android.text.format.DateFormat
import android.text.format.Formatter
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.widget.ImageButton
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.PopupMenu
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.recyclerview.widget.LinearLayoutManager
import androidx.recyclerview.widget.RecyclerView
import com.google.android.material.button.MaterialButton
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.progressindicator.LinearProgressIndicator
import java.io.File
import java.io.IOException
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors

/** Lists, exports, imports and deletes the game saves on the configured HDD image. */
class SaveManagerActivity : AppCompatActivity() {

  companion object {
    private const val PREFS_NAME = "x1box_prefs"
    private const val STATE_PENDING_TITLES = "pending_export_titles"
    private const val STATE_PENDING_SAVES = "pending_export_saves"
  }

  private val prefs by lazy { getSharedPreferences(PREFS_NAME, MODE_PRIVATE) }
  private val worker: ExecutorService = Executors.newSingleThreadExecutor()

  private lateinit var storageText: TextView
  private lateinit var storageBar: LinearProgressIndicator
  private lateinit var busyBar: LinearProgressIndicator
  private lateinit var emptyText: TextView
  private lateinit var importButton: MaterialButton
  private lateinit var exportAllButton: MaterialButton
  private lateinit var cloudButton: MaterialButton
  private val adapter = TitleAdapter()

  private var inventory: XboxSaveManager.Inventory? = null
  private var titleDialog: AlertDialog? = null
  private var busy = false

  /* What the export ZIP picker is choosing a destination for. */
  private var pendingExportTitles: ArrayList<String> = arrayListOf()
  private var pendingExportSaves: ArrayList<String> = arrayListOf()

  private val createExportZip =
    registerForActivityResult(ActivityResultContracts.CreateDocument("application/zip")) { uri ->
      if (uri != null) {
        exportTo(uri, pendingExportTitles.toList(), pendingExportSaves.toList())
      }
      pendingExportTitles = arrayListOf()
      pendingExportSaves = arrayListOf()
    }

  private val pickCloudFolder =
    registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
      if (uri != null) {
        runCatching {
          contentResolver.takePersistableUriPermission(
            uri, Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION)
          CloudSaves.connectTree(this, uri)
        }.onFailure { error ->
          Toast.makeText(this, getString(R.string.cloud_saves_connect_failed, error.message ?: error.javaClass.simpleName),
            Toast.LENGTH_LONG).show()
        }
        showCloudDialog()
      }
    }

  private val driveSignIn =
    registerForActivityResult(ActivityResultContracts.StartIntentSenderForResult()) { result ->
      if (result.resultCode != RESULT_OK) return@registerForActivityResult
      runCatching { Identity.getAuthorizationClient(this).getAuthorizationResultFromIntent(result.data) }
        .onSuccess(::finishDriveSignIn)
        .onFailure(::driveSignInFailed)
    }

  private val pickImportZip =
    registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
      if (uri != null) {
        confirmImport(uri)
      }
    }

  override fun onCreate(savedInstanceState: Bundle?) {
    super.onCreate(savedInstanceState)
    OrientationLocker(this).enable()
    setContentView(R.layout.activity_save_manager)
    LibraryUi.applyTheme(this)
    EdgeToEdgeHelper.enable(this)
    EdgeToEdgeHelper.applySystemBarPadding(findViewById(R.id.save_manager_root))

    savedInstanceState?.let { state ->
      pendingExportTitles = state.getStringArrayList(STATE_PENDING_TITLES) ?: arrayListOf()
      pendingExportSaves = state.getStringArrayList(STATE_PENDING_SAVES) ?: arrayListOf()
    }

    storageText = findViewById(R.id.tv_save_manager_storage)
    storageBar = findViewById(R.id.progress_save_manager_storage)
    busyBar = findViewById(R.id.progress_save_manager_busy)
    emptyText = findViewById(R.id.tv_save_manager_empty)
    importButton = findViewById(R.id.btn_save_manager_import)
    exportAllButton = findViewById(R.id.btn_save_manager_export_all)
    cloudButton = findViewById(R.id.btn_save_manager_cloud)
    cloudButton.setOnClickListener { showCloudDialog() }

    findViewById<RecyclerView>(R.id.recycler_save_titles).apply {
      layoutManager = LinearLayoutManager(this@SaveManagerActivity)
      adapter = this@SaveManagerActivity.adapter
    }

    importButton.setOnClickListener {
      pickImportZip.launch(arrayOf("application/zip", "application/x-zip-compressed", "application/octet-stream"))
    }
    exportAllButton.setOnClickListener {
      val titles = inventory?.titles.orEmpty()
      if (titles.isEmpty()) {
        Toast.makeText(this, R.string.save_manager_nothing_to_export, Toast.LENGTH_SHORT).show()
      } else {
        val stamp = SimpleDateFormat("yyyyMMdd", Locale.US).format(Date())
        requestExport("xbox-saves-$stamp.zip", titles.map { it.titleId }, emptyList())
      }
    }

    refresh()
  }

  override fun onSaveInstanceState(outState: Bundle) {
    super.onSaveInstanceState(outState)
    outState.putStringArrayList(STATE_PENDING_TITLES, pendingExportTitles)
    outState.putStringArrayList(STATE_PENDING_SAVES, pendingExportSaves)
  }

  override fun onDestroy() {
    titleDialog?.dismiss()
    worker.shutdown()
    super.onDestroy()
  }

  /* xemu's HDD image, or without one the hakuX core's E: folder. */
  private fun resolveDrive(): File =
    prefs.getString("hddPath", null)?.let(::File)?.takeIf { it.isFile }
      ?: HakuxHddSync.drive(this)

  /* Runs [work] off the main thread with the controls disabled, then [done] on it. */
  private fun <T> runBusy(work: (File) -> T, done: (Result<T>) -> Unit) {
    val hddFile = resolveDrive()
    if (busy) {
      return
    }
    setBusy(true)
    worker.execute {
      val result = runCatching { work(hddFile) }
      runOnUiThread {
        if (isDestroyed) {
          return@runOnUiThread
        }
        setBusy(false)
        done(result)
      }
    }
  }

  private fun setBusy(value: Boolean) {
    busy = value
    busyBar.visibility = if (value) View.VISIBLE else View.INVISIBLE
    importButton.isEnabled = !value
    exportAllButton.isEnabled = !value
    cloudButton.isEnabled = !value
  }

  private fun refresh() {
    storageText.setText(R.string.save_manager_loading)
    runBusy(
      work = { hddFile ->
        HakuxHddSync.importAfterRun(this)   /* a hakuX run's saves are the image's too */
        XboxSaveManager.scan(hddFile, XbeMetadataCache(this).knownTitles())
      },
      done = { result ->
        result.onSuccess(::showInventory).onFailure { error ->
          inventory = null
          adapter.submit(emptyList())
          storageText.text = ""
          emptyText.text = getString(R.string.save_manager_read_failed, error.message ?: error.javaClass.simpleName)
          emptyText.visibility = View.VISIBLE
        }
      },
    )
  }

  private fun showInventory(value: XboxSaveManager.Inventory) {
    inventory = value
    storageText.text = getString(
      R.string.save_manager_storage,
      Formatter.formatShortFileSize(this, value.freeBytes),
      Formatter.formatShortFileSize(this, value.totalBytes),
      value.titles.size,
    )
    storageBar.visibility = View.VISIBLE
    storageBar.progress = if (value.totalBytes > 0) {
      ((value.totalBytes - value.freeBytes) * 1000 / value.totalBytes).toInt()
    } else {
      0
    }
    adapter.submit(value.titles)
    emptyText.setText(R.string.save_manager_empty)
    emptyText.visibility = if (value.titles.isEmpty()) View.VISIBLE else View.GONE
  }

  private fun formatSize(bytes: Long): String = Formatter.formatShortFileSize(this, bytes)

  private fun formatDate(millis: Long): String? = millis.takeIf { it > 0 }?.let {
    DateFormat.getMediumDateFormat(this).format(Date(it)) + " " +
      DateFormat.getTimeFormat(this).format(Date(it))
  }

  private fun titleDetails(title: XboxSaveManager.SaveTitle): String = getString(
    R.string.save_manager_title_details,
    title.titleId.uppercase(Locale.ROOT),
    resources.getQuantityString(R.plurals.save_manager_save_count, title.saves.size, title.saves.size),
    formatSize(title.sizeBytes),
  )

  private fun showTitle(title: XboxSaveManager.SaveTitle) {
    val view = LayoutInflater.from(this).inflate(R.layout.dialog_save_title, null)
    bindIcon(view.findViewById(R.id.img_save_dialog_icon), title.icon)
    view.findViewById<TextView>(R.id.tv_save_dialog_name).text = title.name
    view.findViewById<TextView>(R.id.tv_save_dialog_details).text = titleDetails(title)
    view.findViewById<View>(R.id.tv_save_dialog_empty).visibility =
      if (title.saves.isEmpty()) View.VISIBLE else View.GONE

    val list = view.findViewById<LinearLayout>(R.id.layout_save_dialog_saves)
    for (save in title.saves) {
      val row = LayoutInflater.from(this).inflate(R.layout.item_save_entry, list, false)
      bindIcon(row.findViewById(R.id.img_save_entry_icon), save.icon)
      row.findViewById<TextView>(R.id.tv_save_entry_name).text = save.name
      row.findViewById<TextView>(R.id.tv_save_entry_details).text =
        listOfNotNull(formatDate(save.modifiedMillis), formatSize(save.sizeBytes)).joinToString(" · ")
      val menuButton = row.findViewById<ImageButton>(R.id.btn_save_entry_menu)
      val showMenu = { showSaveMenu(menuButton, title, save) }
      menuButton.setOnClickListener { showMenu() }
      row.setOnClickListener { showMenu() }
      list.addView(row)
    }

    addCloudToggle(view, title)

    titleDialog?.dismiss()
    titleDialog = MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setView(view)
      .setPositiveButton(R.string.save_manager_export_game) { _, _ ->
        requestExport("${safeFileName(title.name)} saves.zip", listOf(title.titleId), emptyList())
      }
      .setNeutralButton(R.string.save_manager_delete_game) { _, _ -> confirmDeleteTitle(title) }
      .setNegativeButton(R.string.save_manager_close, null)
      .setOnDismissListener { titleDialog = null }
      .show()
  }

  private fun showSaveMenu(anchor: View, title: XboxSaveManager.SaveTitle, save: XboxSaveManager.SaveGame) {
    PopupMenu(this, anchor).apply {
      menu.add(0, 1, 0, R.string.save_manager_export)
      menu.add(0, 2, 1, R.string.save_manager_delete)
      setOnMenuItemClickListener { item ->
        when (item.itemId) {
          1 -> requestExport(
            "${safeFileName(title.name)} - ${safeFileName(save.name)}.zip",
            emptyList(),
            listOf(save.exportPath),
          )
          2 -> confirmDeleteSave(title, save)
        }
        true
      }
      show()
    }
  }

  // ---- cloud saves ----------------------------------------------------------------------

  private fun addCloudToggle(view: View, title: XboxSaveManager.SaveTitle) {
    if (!CloudSaves.isConnected(this)) return
    val column = (view as ViewGroup).getChildAt(0) as? LinearLayout ?: return
    val toggle = MaterialSwitch(this).apply {
      text = getString(R.string.cloud_saves_game_toggle)
      isChecked = CloudSaves.isEnabled(this@SaveManagerActivity, title.titleId)
    }
    val status = TextView(this).apply {
      setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall)
      CloudSaves.lastStatus(this@SaveManagerActivity, title.titleId)?.let {
        text = getString(R.string.cloud_saves_game_status, outcomeText(it))
      }
    }
    column.addView(toggle, 1)
    column.addView(status, 2)
    toggle.setOnCheckedChangeListener { _, on ->
      CloudSaves.setEnabled(this, title.titleId, on)
      if (on) {
        titleDialog?.dismiss()
        syncTitles(listOf(title.titleId), names = mapOf(title.titleId to title.name))
      }
    }
  }

  private fun outcomeText(outcome: CloudSaves.Outcome): String = getString(
    when (outcome) {
      CloudSaves.Outcome.UP_TO_DATE -> R.string.cloud_saves_outcome_up_to_date
      CloudSaves.Outcome.UPLOADED -> R.string.cloud_saves_outcome_uploaded
      CloudSaves.Outcome.DOWNLOADED -> R.string.cloud_saves_outcome_downloaded
      CloudSaves.Outcome.CONFLICT -> R.string.cloud_saves_outcome_conflict
      CloudSaves.Outcome.NO_SAVES -> R.string.cloud_saves_outcome_no_saves
      CloudSaves.Outcome.BUSY -> R.string.cloud_saves_outcome_busy
      CloudSaves.Outcome.NOT_CONNECTED -> R.string.cloud_saves_outcome_not_connected
    },
  )

  private fun showCloudDialog() {
    val where = CloudSaves.describe(this)
    val builder = MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.cloud_saves_title)
    if (where == null) {
      builder.setMessage(R.string.cloud_saves_not_connected)
        .setPositiveButton(R.string.cloud_saves_connect_ellipsis) { _, _ -> showCloudChoices() }
        .setNegativeButton(R.string.save_manager_close, null)
    } else {
      builder.setView(cloudStatesView(where))
        .setPositiveButton(R.string.cloud_saves_sync_all) { _, _ ->
          val names = inventory?.titles.orEmpty().associate { it.titleId.lowercase(Locale.ROOT) to it.name }
          syncTitles(CloudSaves.enabledTitles(this).toList(), names)
        }
        .setNeutralButton(R.string.cloud_saves_disconnect) { _, _ -> CloudSaves.disconnect(this) }
        .setNegativeButton(R.string.save_manager_close, null)
    }
    builder.show()
  }

  private fun showCloudChoices() {
    val choices = arrayOf(
      getString(R.string.cloud_saves_google_drive),
      getString(R.string.cloud_saves_pick_folder),
      getString(R.string.cloud_saves_webdav),
    )
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.cloud_saves_title)
      .setItems(choices) { _, which ->
        when (which) {
          0 -> startDriveSignIn()
          1 -> pickCloudFolder.launch(null)
          else -> showWebDavDialog()
        }
      }
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  /* Google's account picker and consent screen, then a token for the drive.file scope. */
  private fun startDriveSignIn() {
    Identity.getAuthorizationClient(this).authorize(GoogleDrive.request(null))
      .addOnSuccessListener { result ->
        val pending = result.pendingIntent
        if (result.hasResolution() && pending != null) {
          driveSignIn.launch(IntentSenderRequest.Builder(pending.intentSender).build())
        } else {
          finishDriveSignIn(result)
        }
      }
      .addOnFailureListener(::driveSignInFailed)
  }

  private fun finishDriveSignIn(result: AuthorizationResult) {
    val token = result.accessToken ?: return driveSignInFailed(IllegalStateException("no access token"))
    runBusy(
      work = { CloudSaves.connectDrive(this, token) },
      done = { r -> r.onSuccess { showCloudDialog() }.onFailure(::driveSignInFailed) },
    )
  }

  private fun driveSignInFailed(error: Throwable) {
    val message = if ((error as? ApiException)?.statusCode == GoogleDrive.DEVELOPER_ERROR) {
      getString(R.string.cloud_saves_drive_not_set_up)
    } else {
      getString(R.string.cloud_saves_connect_failed, error.message ?: error.javaClass.simpleName)
    }
    Toast.makeText(this, message, Toast.LENGTH_LONG).show()
  }

  private fun showWebDavDialog() {
    val pad = (20 * resources.displayMetrics.density).toInt()
    fun field(hint: Int, type: Int) = EditText(this).apply { setHint(hint); inputType = type; isSingleLine = true }
    val url = field(R.string.cloud_saves_webdav_url, InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_URI)
    val user = field(R.string.cloud_saves_webdav_user, InputType.TYPE_CLASS_TEXT)
    val password = field(R.string.cloud_saves_webdav_password,
      InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD)
    val form = LinearLayout(this).apply {
      orientation = LinearLayout.VERTICAL
      setPadding(pad, pad / 2, pad, 0)
      addView(url)
      addView(user)
      addView(password)
    }
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.cloud_saves_webdav)
      .setView(form)
      .setPositiveButton(R.string.cloud_saves_connect) { _, _ ->
        val u = url.text.toString()
        val n = user.text.toString()
        val p = password.text.toString()
        runBusy(
          work = { CloudSaves.connectWebDav(this, u, n, p) },
          done = { result ->
            result.onSuccess { showCloudDialog() }.onFailure { error ->
              Toast.makeText(this, getString(R.string.cloud_saves_connect_failed,
                error.message ?: error.javaClass.simpleName), Toast.LENGTH_LONG).show()
            }
          },
        )
      }
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  /*
   * The connected dialog's body: where the saves go, then hakuX's savestates (CloudStates):
   * their automatic sync, and Back up / Restore now.
   */
  private fun cloudStatesView(where: String): View {
    val dp = resources.displayMetrics.density
    fun px(v: Int) = (v * dp).toInt()
    lateinit var dialogView: LinearLayout
    dialogView = LinearLayout(this).apply {
      orientation = LinearLayout.VERTICAL
      setPadding(px(24), px(12), px(24), 0)
      addView(TextView(context).apply {
        text = getString(R.string.cloud_saves_connected, where)
        setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodyMedium)
      })
      addView(MaterialSwitch(context).apply {
        text = getString(R.string.cloud_saves_frontend_sync)
        isChecked = CloudSaves.syncBeforeFrontendLaunch(this@SaveManagerActivity)
        setOnCheckedChangeListener { _, on -> CloudSaves.setSyncBeforeFrontendLaunch(this@SaveManagerActivity, on) }
      })
      addView(TextView(context).apply {
        text = getString(R.string.cloud_saves_frontend_sync_help)
        setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall)
      })
      addView(TextView(context).apply {
        text = getString(R.string.cloud_states_header)
        setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_TitleSmall)
        setPadding(0, px(20), 0, px(4))
      })
      addView(TextView(context).apply {
        text = getString(R.string.cloud_states_help)
        setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall)
      })
      addView(MaterialSwitch(context).apply {
        text = getString(R.string.cloud_states_auto)
        isChecked = CloudStates.isAuto(this@SaveManagerActivity)
        setOnCheckedChangeListener { _, on -> CloudStates.setAuto(this@SaveManagerActivity, on) }
      })
      val row = LinearLayout(context).apply { orientation = LinearLayout.HORIZONTAL }
      fun button(label: Int, upload: Boolean) = MaterialButton(
        context, null, com.google.android.material.R.attr.materialButtonOutlinedStyle,
      ).apply {
        text = getString(label)
        setOnClickListener { syncStates(upload) }
      }
      row.addView(button(R.string.cloud_states_backup, true),
        LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = px(4) })
      row.addView(button(R.string.cloud_states_restore, false),
        LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { marginStart = px(4) })
      addView(row)
    }
    return android.widget.ScrollView(this).apply { addView(dialogView) }
  }

  /** Back up (this device's newer states up) or Restore (the cloud's newer states down). */
  private fun syncStates(upload: Boolean) {
    Toast.makeText(this, if (upload) R.string.cloud_states_backing_up else R.string.cloud_states_restoring,
      Toast.LENGTH_SHORT).show()
    runBusy(
      work = { CloudStates.sync(this, upload = upload, download = !upload) },
      done = { result ->
        val r = result.getOrNull()
        val msg = when {
          r == null -> getString(R.string.cloud_saves_sync_failed, result.exceptionOrNull()?.message ?: "?")
          r.error != null -> getString(R.string.cloud_saves_sync_failed, r.error)
          upload -> resources.getQuantityString(R.plurals.cloud_states_uploaded, r.uploaded, r.uploaded)
          else -> resources.getQuantityString(R.plurals.cloud_states_downloaded, r.downloaded, r.downloaded) +
            if (r.unknownGames > 0) "\n" + getString(R.string.cloud_states_unknown_games) else ""
        }
        Toast.makeText(this, msg, Toast.LENGTH_LONG).show()
      },
    )
  }

  /** Syncs [titleIds] now; conflicts are then asked about one at a time. */
  private fun syncTitles(titleIds: List<String>, names: Map<String, String>) {
    if (titleIds.isEmpty()) return
    runBusy(
      work = {
        titleIds.map { id ->
          id to runCatching { CloudSaves.sync(this, id) }
        }
      },
      done = { result ->
        val results = result.getOrElse { emptyList() }
        val failure = results.firstNotNullOfOrNull { it.second.exceptionOrNull() }
        if (failure != null) {
          Toast.makeText(this, getString(R.string.cloud_saves_sync_failed,
            failure.message ?: failure.javaClass.simpleName), Toast.LENGTH_LONG).show()
        } else {
          val synced = results.count { it.second.getOrNull()?.outcome != CloudSaves.Outcome.BUSY }
          Toast.makeText(this, getString(R.string.cloud_saves_sync_done, synced), Toast.LENGTH_SHORT).show()
        }
        val conflicts = results.mapNotNull { (id, r) ->
          r.getOrNull()?.takeIf { it.outcome == CloudSaves.Outcome.CONFLICT }?.let { id to it }
        }
        askConflicts(conflicts, names)
        if (results.any { it.second.getOrNull()?.outcome == CloudSaves.Outcome.DOWNLOADED }) {
          refresh()
        }
      },
    )
  }

  private fun askConflicts(conflicts: List<Pair<String, CloudSaves.Result>>, names: Map<String, String>) {
    val (id, result) = conflicts.firstOrNull() ?: return
    val rest = conflicts.drop(1)
    val choices = result.choices
    val labels = choices.map { v ->
      getString(R.string.cloud_saves_conflict_item, v.device.ifEmpty { "?" }, formatDate(v.time) ?: "",
        if (v.state == result.local) getString(R.string.cloud_saves_conflict_this_device) else "")
    }.toTypedArray()
    var picked = 0
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(getString(R.string.cloud_saves_conflict_title) + " — " + (names[id] ?: id.uppercase(Locale.ROOT)))
      .setSingleChoiceItems(labels, 0) { _, which -> picked = which }
      .setPositiveButton(R.string.cloud_saves_keep) { _, _ ->
        val choice = choices[picked]
        runBusy(
          work = { CloudSaves.choose(this, id, choice) },
          done = { r ->
            r.onFailure { error ->
              Toast.makeText(this, getString(R.string.cloud_saves_sync_failed,
                error.message ?: error.javaClass.simpleName), Toast.LENGTH_LONG).show()
            }
            refresh()
            askConflicts(rest, names)
          },
        )
      }
      .setNegativeButton(android.R.string.cancel) { _, _ -> askConflicts(rest, names) }
      .show()
  }

  private fun requestExport(suggestedName: String, titleIds: List<String>, savePaths: List<String>) {
    pendingExportTitles = ArrayList(titleIds)
    pendingExportSaves = ArrayList(savePaths)
    createExportZip.launch(suggestedName)
  }

  private fun exportTo(uri: Uri, titleIds: List<String>, savePaths: List<String>) {
    runBusy(
      work = { hddFile ->
        val output = contentResolver.openOutputStream(uri, "wt")
          ?: throw IOException("Could not open the destination file.")
        output.use {
          XboxSaveManager.exportZip(hddFile, titleIds, savePaths, it, File(cacheDir, "save-export"))
        }
      },
      done = { result ->
        result.onSuccess {
          Toast.makeText(this, R.string.save_manager_export_done, Toast.LENGTH_SHORT).show()
        }.onFailure { error ->
          Toast.makeText(
            this,
            getString(R.string.save_manager_export_failed, error.message ?: error.javaClass.simpleName),
            Toast.LENGTH_LONG,
          ).show()
        }
      },
    )
  }

  private fun confirmImport(uri: Uri) {
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.save_manager_import_title)
      .setMessage(R.string.save_manager_import_message)
      .setPositiveButton(R.string.save_manager_import) { _, _ -> importFrom(uri) }
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  private fun importFrom(uri: Uri) {
    runBusy(
      work = { hddFile ->
        val input = contentResolver.openInputStream(uri)
          ?: throw IOException("Could not open the selected file.")
        input.use { XboxSaveManager.importZip(hddFile, it, File(cacheDir, "save-import")) }
      },
      done = { result ->
        result.onSuccess { titleIds ->
          val names = titleIds.map { id ->
            inventory?.titles?.firstOrNull { it.titleId.equals(id, ignoreCase = true) }?.name
              ?: id.uppercase(Locale.ROOT)
          }
          Toast.makeText(
            this,
            getString(R.string.save_manager_import_done, names.joinToString(", ")),
            Toast.LENGTH_LONG,
          ).show()
        }.onFailure { error ->
          Toast.makeText(
            this,
            getString(R.string.save_manager_import_failed, error.message ?: error.javaClass.simpleName),
            Toast.LENGTH_LONG,
          ).show()
        }
        refresh()
      },
    )
  }

  private fun confirmDeleteSave(title: XboxSaveManager.SaveTitle, save: XboxSaveManager.SaveGame) {
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.save_manager_delete_save_title)
      .setMessage(getString(R.string.save_manager_delete_save_message, save.name, title.name))
      .setPositiveButton(R.string.save_manager_delete) { _, _ ->
        runDelete { hddFile -> XboxSaveManager.delete(hddFile, save) }
      }
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  private fun confirmDeleteTitle(title: XboxSaveManager.SaveTitle) {
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.save_manager_delete_game_title)
      .setMessage(getString(R.string.save_manager_delete_game_message, title.name))
      .setPositiveButton(R.string.save_manager_delete) { _, _ ->
        runDelete { hddFile -> XboxSaveManager.delete(hddFile, title) }
      }
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  private fun runDelete(work: (File) -> Unit) {
    titleDialog?.dismiss()
    runBusy(work) { result ->
      result.onSuccess {
        Toast.makeText(this, R.string.save_manager_delete_done, Toast.LENGTH_SHORT).show()
      }.onFailure { error ->
        Toast.makeText(
          this,
          getString(R.string.save_manager_delete_failed, error.message ?: error.javaClass.simpleName),
          Toast.LENGTH_LONG,
        ).show()
      }
      refresh()
    }
  }

  private fun bindIcon(view: ImageView, bitmap: android.graphics.Bitmap?) {
    if (bitmap != null) {
      view.setImageBitmap(bitmap)
      view.setPadding(0, 0, 0, 0)
    } else {
      view.setImageResource(R.drawable.ic_xemu_hard_drive)
      val pad = (view.resources.displayMetrics.density * 12).toInt()
      view.setPadding(pad, pad, pad, pad)
    }
  }

  private fun safeFileName(name: String): String =
    name.replace(Regex("[\\\\/:*?\"<>|\\p{Cntrl}]"), "_").trim().ifEmpty { "save" }.take(80)

  private inner class TitleAdapter : RecyclerView.Adapter<TitleAdapter.Holder>() {
    private var titles: List<XboxSaveManager.SaveTitle> = emptyList()

    inner class Holder(view: View) : RecyclerView.ViewHolder(view) {
      val icon: ImageView = view.findViewById(R.id.img_save_title_icon)
      val name: TextView = view.findViewById(R.id.tv_save_title_name)
      val details: TextView = view.findViewById(R.id.tv_save_title_details)
    }

    @android.annotation.SuppressLint("NotifyDataSetChanged")
    fun submit(value: List<XboxSaveManager.SaveTitle>) {
      titles = value
      notifyDataSetChanged()
    }

    override fun getItemCount(): Int = titles.size

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): Holder =
      Holder(LayoutInflater.from(parent.context).inflate(R.layout.item_save_title, parent, false))

    override fun onBindViewHolder(holder: Holder, position: Int) {
      val title = titles[position]
      bindIcon(holder.icon, title.icon)
      holder.name.text = title.name
      holder.details.text = titleDetails(title)
      holder.itemView.setOnClickListener {
        if (!busy) {
          showTitle(title)
        }
      }
    }
  }
}
