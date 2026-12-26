package com.izzy2lost.x1box.cloud

import android.app.ActivityManager
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import android.util.Log
import com.izzy2lost.x1box.HakuxHddSync
import com.izzy2lost.x1box.XboxSaveManager
import java.io.File
import java.io.IOException
import java.security.KeyStore
import java.security.MessageDigest
import java.util.Locale
import java.util.UUID
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec
import org.json.JSONArray
import org.json.JSONObject

/**
 * Cloud sync of the games' saves (UDATA/<title id>), one game at a time, for the games the
 * user turned it on for. The idea comes from BoxForever's in-game save sync; this is our own
 * implementation.
 *
 * Nothing in the cloud folder is ever overwritten or deleted. Each upload is a new version:
 * `<title>_<id>.zip` with the save files, then `<title>_<id>.json` naming the content's hash
 * (state), the versions it follows (parents), the device and the time. A version without its
 * .json is an unfinished upload and is ignored. The heads (versions no other one follows) are
 * the game's current saves; two heads mean two devices played from the same saves, a
 * conflict, which the user resolves by picking one. The pick is uploaded again as a version
 * following both, so every device then agrees. Each device remembers per game the version
 * its saves last matched (its base) to tell its own changes from the cloud's.
 */
object CloudSaves {
  private const val TAG = "x1box-cloud"
  private const val PREFS = "x1box_cloud"
  private const val SUBFOLDER = "x1box-saves"
  private const val KEY_ALIAS = "x1box_cloud_credentials"
  private const val MAX_META = 4096
  private val TITLE = Regex("^[0-9a-f]{8}$")
  private val VERSION_FILE = Regex("^([0-9a-f]{8})_([0-9a-f]{64})_([0-9a-f]{32})\\.json$")

  enum class Outcome { NOT_CONNECTED, UP_TO_DATE, UPLOADED, DOWNLOADED, CONFLICT, NO_SAVES, BUSY }

  /** One version of a game's saves in the cloud. */
  data class Version(
    val title: String,
    val state: String,
    val nonce: String,
    val parents: List<String>,
    val time: Long,
    val device: String,
    val bytes: Long,
    val sha256: String,
  ) {
    val id: String get() = "${state}_$nonce"
    val archive: String get() = "${title}_$id.zip"
    val meta: String get() = "${title}_$id.json"
  }

  data class Result(val outcome: Outcome, val choices: List<Version> = emptyList(), val local: String? = null)

  private val lock = Any()

  private fun prefs(context: Context) = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

  // ---- connection --------------------------------------------------------------------------

  sealed class Connection {
    data class Tree(val uri: Uri) : Connection()
    data class WebDav(val url: String, val user: String) : Connection()
    data class Drive(val email: String) : Connection()
  }

  fun connection(context: Context): Connection? {
    val p = prefs(context)
    return when (p.getString("type", null)) {
      "tree" -> p.getString("tree", null)?.let { Connection.Tree(Uri.parse(it)) }
      "webdav" -> {
        val url = p.getString("url", null) ?: return null
        Connection.WebDav(url, p.getString("user", "") ?: "")
      }
      "drive" -> Connection.Drive(p.getString("email", "") ?: "")
      else -> null
    }
  }

  fun isConnected(context: Context) = connection(context) != null

  /** A folder from the system picker (its permission already taken persistably). */
  fun connectTree(context: Context, uri: Uri) {
    prefs(context).edit().clear().putString("type", "tree").putString("tree", uri.toString())
      .putStringSet("titles", enabledTitles(context)).apply()
  }

  /** Tests the server first; throws with the reason when it doesn't work. */
  fun connectWebDav(context: Context, url: String, user: String, password: String) {
    val clean = url.trim()
    require(clean.startsWith("https://") || clean.startsWith("http://")) { "The address must start with https://" }
    WebDavFolder(clean, user, password, SUBFOLDER).names()
    prefs(context).edit().clear().putString("type", "webdav").putString("url", clean).putString("user", user)
      .putString("secret", encrypt(password)).putStringSet("titles", enabledTitles(context)).apply()
  }

  /**
   * Google Drive, with a token from the sign-in the save manager ran. Tests it by making or
   * listing the folder; throws with the reason when that fails.
   */
  fun connectDrive(context: Context, token: String) {
    GoogleDriveFolder(token, SUBFOLDER).names()
    val email = GoogleDrive.email(token).orEmpty()
    prefs(context).edit().clear().putString("type", "drive").putString("email", email)
      .putStringSet("titles", enabledTitles(context)).apply()
  }

  fun disconnect(context: Context) {
    val titles = enabledTitles(context)
    val tree = (connection(context) as? Connection.Tree)?.uri
    prefs(context).edit().clear().putStringSet("titles", titles).apply()
    if (tree != null) {
      runCatching {
        context.contentResolver.releasePersistableUriPermission(
          tree, Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION)
      }
    }
  }

  /** Shown in the UI. */
  fun describe(context: Context): String? = when (val c = connection(context)) {
    is Connection.Tree -> Uri.decode(c.uri.lastPathSegment ?: c.uri.toString()).substringAfterLast(':')
      .ifEmpty { c.uri.toString() }
    is Connection.WebDav -> if (c.user.isNotEmpty()) "${c.user} @ ${Uri.parse(c.url).host}" else c.url
    is Connection.Drive -> if (c.email.isNotEmpty()) "Google Drive (${c.email})" else "Google Drive"
    null -> null
  }

  private fun folder(context: Context): CloudFolder? = folder(context, SUBFOLDER)

  /** The connection's folder of that name (the saves', or CloudStates' "x1box-states"). */
  internal fun folder(context: Context, subfolder: String): CloudFolder? = when (val c = connection(context)) {
    is Connection.Tree -> DocumentTreeFolder(context.contentResolver, c.uri, subfolder)
    is Connection.WebDav -> WebDavFolder(c.url, c.user, decrypt(prefs(context).getString("secret", "") ?: ""), subfolder)
    is Connection.Drive -> GoogleDriveFolder(GoogleDrive.token(context, c.email.ifEmpty { null }), subfolder)
    null -> null
  }

  /** Separates each connection's bases: a different folder has a different history. */
  internal fun connectionKey(context: Context): String =
    sha256Hex((connection(context)?.toString() ?: "").toByteArray()).take(16)

  // ---- per-game opt-in ---------------------------------------------------------------------

  fun enabledTitles(context: Context): Set<String> =
    prefs(context).getStringSet("titles", emptySet())!!.filter(TITLE::matches).toSet()

  fun isEnabled(context: Context, titleId: String) = titleId.lowercase(Locale.ROOT) in enabledTitles(context)

  fun setEnabled(context: Context, titleId: String, on: Boolean) {
    val id = titleId.lowercase(Locale.ROOT)
    require(TITLE.matches(id))
    val titles = enabledTitles(context).toMutableSet()
    if (on) titles += id else titles -= id
    prefs(context).edit().putStringSet("titles", titles).apply()
    if (on) CloudSaveJob.schedule(context)
  }

  // ---- sync --------------------------------------------------------------------------------

  /**
   * Brings one game's saves and the cloud's together. Runs off the main thread; it opens the
   * HDD, so it waits for a game that is still running to be gone, and returns BUSY then.
   */
  fun sync(context: Context, titleId: String): Result = synchronized(lock) {
    val id = titleId.lowercase(Locale.ROOT)
    val folder = folder(context) ?: return Result(Outcome.NOT_CONNECTED)
    if (emulatorRunning(context)) return Result(Outcome.BUSY)
    /* a hakuX run's saves are the image's first */
    if (!writing(context) { HakuxHddSync.importAfterRun(context) }) return Result(Outcome.BUSY)
    val drive = drive(context)
    val work = File(context.cacheDir, "cloud-sync").apply { deleteRecursively(); mkdirs() }
    try {
      val versions = versions(folder, id)
      val byId = versions.associateBy { it.id }
      val heads = heads(versions)
      val baseId = base(context, id)
      val baseState = baseId?.let { byId[it]?.state } ?: prefs(context).getString(baseStateKey(context, id), null)
      val localDir = File(work, "local")
      val local = if (XboxSaveManager.exportTitleSaves(drive, id, localDir)) treeHash(localDir) else null

      if (heads.isEmpty()) {
        if (local == null) return Result(Outcome.NO_SAVES)
        val v = publish(context, folder, id, localDir, local, emptyList(), work)
        remember(context, id, v)
        return Result(Outcome.UPLOADED)
      }
      if (heads.size == 1) {
        val head = heads[0]
        return when {
          local == head.state -> { remember(context, id, head); Result(Outcome.UP_TO_DATE) }
          local == null && baseId == head.id -> Result(Outcome.UP_TO_DATE)   /* deleted here: not spread */
          local == null || local == baseState -> {
            if (!install(context, folder, head, drive, work)) return Result(Outcome.BUSY)
            remember(context, id, head)
            Result(Outcome.DOWNLOADED)
          }
          baseId == head.id -> {
            val v = publish(context, folder, id, localDir, local, listOf(head.id), work)
            remember(context, id, v)
            Result(Outcome.UPLOADED)
          }
          else -> conflict(context, folder, id, versions, heads, baseId, local, localDir, work)
        }
      }
      if (local != null && heads.all { it.state == local }) {
        remember(context, id, heads.maxBy { it.time })
        return Result(Outcome.UP_TO_DATE)
      }
      return conflict(context, folder, id, versions, heads, baseId, local, localDir, work)
    } finally {
      work.deleteRecursively()
    }
  }

  /** Two lines of saves: this device's goes up as one more head, and the user picks. */
  private fun conflict(
    context: Context, folder: CloudFolder, id: String, versions: List<Version>, heads: List<Version>,
    baseId: String?, local: String?, localDir: File, work: File,
  ): Result {
    var all = heads
    if (local != null && heads.none { it.state == local }) {
      val parent = baseId?.takeIf { b -> versions.any { it.id == b } }
      all = heads + publish(context, folder, id, localDir, local, listOfNotNull(parent), work)
    }
    val choices = all.distinctBy { it.state }.sortedByDescending { it.time }
    Log.i(TAG, "$id: ${choices.size} versions to choose from")
    return Result(Outcome.CONFLICT, choices, local)
  }

  /** The user's pick of a conflict's versions: installed here, and made the one head. */
  fun choose(context: Context, titleId: String, choice: Version): Result = synchronized(lock) {
    val id = titleId.lowercase(Locale.ROOT)
    val folder = folder(context) ?: return Result(Outcome.NOT_CONNECTED)
    if (emulatorRunning(context)) return Result(Outcome.BUSY)
    HakuxHddSync.importAfterRun(context)
    val drive = drive(context)
    val work = File(context.cacheDir, "cloud-sync").apply { deleteRecursively(); mkdirs() }
    try {
      val versions = versions(folder, id)
      val heads = heads(versions)
      val picked = versions.firstOrNull { it.id == choice.id } ?: throw IOException("That version is gone")
      val localDir = File(work, "local")
      val local = if (XboxSaveManager.exportTitleSaves(drive, id, localDir)) treeHash(localDir) else null
      if (local != picked.state) {
        if (!install(context, folder, picked, drive, work)) return Result(Outcome.BUSY)
      }
      val chosen = File(work, "chosen").apply { deleteRecursively() }
      XboxSaveManager.exportTitleSaves(drive, id, chosen)
      val v = publish(context, folder, id, chosen, treeHash(chosen), heads.map { it.id }, work)
      remember(context, id, v)
      Result(Outcome.DOWNLOADED)
    } finally {
      work.deleteRecursively()
    }
  }

  /** Every game turned on; the background job's work. false: try again later. */
  fun syncAll(context: Context, keepGoing: () -> Boolean = { true }): Boolean {
    var complete = true
    for (id in enabledTitles(context)) {
      if (!keepGoing()) return false
      val r = runCatching { sync(context, id) }.getOrElse {
        Log.w(TAG, "$id: sync failed", it)
        null
      }
      if (r == null || r.outcome == Outcome.BUSY) complete = false
      r?.let { status(context, id, it.outcome) }
    }
    return complete
  }

  /**
   * Before a game starts: the cloud's newer saves for it, if any, within [budgetMs], so
   * the game sees them. Quietly skipped when the network is slow or absent.
   */
  fun beforeLaunch(context: Context, titleId: String?, budgetMs: Long = 4000) {
    val id = titleId?.lowercase(Locale.ROOT)?.takeIf(TITLE::matches)
    if (id != null && isConnected(context) && isEnabled(context, id)) {
      val t = Thread { runCatching { status(context, id, sync(context, id).outcome) } }
      t.start()
      t.join(budgetMs)
    }
    /* the game starts now: a sync still going (this one, or the background job's for any game)
       may finish uploading, but not touch the HDD */
    holdWrites()
  }

  /** Whether launches go through [beforeLaunch] (off the main thread: it can wait). */
  fun needsLaunchCheck(context: Context) = isConnected(context)

  /** Optional for external frontends; the library keeps its existing launch check. */
  fun syncBeforeFrontendLaunch(context: Context): Boolean =
    context.getSharedPreferences("x1box_prefs", Context.MODE_PRIVATE)
      .getBoolean("cloud_sync_before_frontend_launch", false)

  fun setSyncBeforeFrontendLaunch(context: Context, enabled: Boolean) {
    context.getSharedPreferences("x1box_prefs", Context.MODE_PRIVATE).edit()
      .putBoolean("cloud_sync_before_frontend_launch", enabled).apply()
  }

  // the last outcome per game, for the save manager's rows
  fun lastStatus(context: Context, titleId: String): Outcome? =
    prefs(context).getString("status_${titleId.lowercase(Locale.ROOT)}", null)
      ?.let { runCatching { Outcome.valueOf(it) }.getOrNull() }

  private fun status(context: Context, id: String, outcome: Outcome) {
    prefs(context).edit().putString("status_$id", outcome.name).apply()
  }

  // ---- versions ----------------------------------------------------------------------------

  private fun versions(folder: CloudFolder, id: String): List<Version> {
    val names = folder.names()
    return names.mapNotNull { name ->
      val m = VERSION_FILE.matchEntire(name) ?: return@mapNotNull null
      if (m.groupValues[1] != id) return@mapNotNull null
      val v = runCatching {
        val j = JSONObject(String(folder.readSmall(name, MAX_META), Charsets.UTF_8))
        val parents = j.optJSONArray("parents") ?: JSONArray()
        Version(
          title = id,
          state = m.groupValues[2],
          nonce = m.groupValues[3],
          parents = (0 until parents.length()).map { parents.getString(it) },
          time = j.getLong("time"),
          device = j.optString("device").take(80),
          bytes = j.getLong("bytes"),
          sha256 = j.getString("sha256"),
        ).takeIf { j.getInt("format") == 1 && j.getString("state") == m.groupValues[2] }
      }.getOrNull()
      v?.takeIf { it.archive in names }
    }
  }

  private fun heads(versions: List<Version>): List<Version> {
    val followed = versions.flatMap { it.parents }.toSet()
    return versions.filter { it.id !in followed }.sortedByDescending { it.time }
  }

  private fun publish(
    context: Context, folder: CloudFolder, id: String, dir: File, state: String,
    parents: List<String>, work: File,
  ): Version {
    val zip = File(work, "up-${UUID.randomUUID()}.zip")
    try {
      ZipOutputStream(zip.outputStream()).use { out -> zipDir(dir, "", out) }
      val v = Version(
        title = id, state = state, nonce = UUID.randomUUID().toString().replace("-", ""),
        parents = parents, time = System.currentTimeMillis(), device = deviceName(),
        bytes = zip.length(), sha256 = fileSha256(zip),
      )
      folder.upload(v.archive, zip)
      val meta = JSONObject().put("format", 1).put("title", id).put("state", state)
        .put("parents", JSONArray(parents)).put("time", v.time).put("device", v.device)
        .put("bytes", v.bytes).put("sha256", v.sha256)
      folder.uploadBytes(v.meta, meta.toString().toByteArray(Charsets.UTF_8))   /* last: it completes the version */
      Log.i(TAG, "$id: uploaded ${v.id} (${v.bytes} bytes, parents $parents)")
      return v
    } finally {
      zip.delete()
    }
  }

  /** false: a game is starting or running, so nothing was written. */
  private fun install(
    context: Context, folder: CloudFolder, v: Version, drive: File, work: File,
  ): Boolean {
    val zip = File(work, "down.zip")
    folder.download(v.archive, zip)
    if (zip.length() != v.bytes || fileSha256(zip) != v.sha256) throw IOException("The download was incomplete")
    val dir = File(work, "down").apply { deleteRecursively(); mkdirs() }
    unzipSafe(zip, dir)
    if (treeHash(dir) != v.state) throw IOException("The downloaded saves don't match their version")
    if (!writing(context) { XboxSaveManager.replaceTitleSaves(drive, v.title, dir) }) return false
    Log.i(TAG, "${v.title}: installed ${v.id} from ${v.device}")
    return true
  }

  /*
   * HDD writes against a game starting: a launch stops new writes from starting and waits
   * for the ones under way. The emulator's process takes a moment to appear, so the launch
   * holds writes off for LAUNCH_HOLD_MS on its own, and emulatorRunning() after that.
   */
  private val writeLock = Object()
  private var writers = 0
  private var launchedAt = 0L
  private const val LAUNCH_HOLD_MS = 15_000L

  private inline fun writing(context: Context, block: () -> Unit): Boolean {
    synchronized(writeLock) {
      val now = android.os.SystemClock.elapsedRealtime()
      if (launchedAt != 0L && now - launchedAt < LAUNCH_HOLD_MS) return false
      if (emulatorRunning(context)) return false
      writers++
    }
    try {
      block()
    } finally {
      synchronized(writeLock) { writers--; writeLock.notifyAll() }
    }
    return true
  }

  /** A game is about to start: returns once no sync is writing to the HDD, and none will. */
  private fun holdWrites() = synchronized(writeLock) {
    launchedAt = android.os.SystemClock.elapsedRealtime()
    while (writers > 0) writeLock.wait()
  }

  private fun baseKey(context: Context, id: String) = "base_${connectionKey(context)}_$id"
  private fun baseStateKey(context: Context, id: String) = "basestate_${connectionKey(context)}_$id"
  private fun base(context: Context, id: String) = prefs(context).getString(baseKey(context, id), null)

  private fun remember(context: Context, id: String, v: Version) {
    prefs(context).edit().putString(baseKey(context, id), v.id).putString(baseStateKey(context, id), v.state).apply()
  }

  // ---- local side --------------------------------------------------------------------------

  /** xemu's HDD image, or without one the hakuX core's E: folder (as the save manager). */
  private fun drive(context: Context): File =
    context.getSharedPreferences("x1box_prefs", Context.MODE_PRIVATE).getString("hddPath", null)
      ?.let(::File)?.takeIf { it.isFile } ?: HakuxHddSync.drive(context)

  /** A game still running owns the HDD (xemu's process, or hakuX's). */
  internal fun emulatorRunning(context: Context): Boolean {
    val am = context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
    val busy = setOf("${context.packageName}:xemu", "${context.packageName}:hakux")
    return am.runningAppProcesses?.any { it.processName in busy } == true
  }

  /** The saves' content: their relative paths and bytes, case-folded and in order. */
  internal fun treeHash(dir: File): String {
    val md = MessageDigest.getInstance("SHA-256")
    fun walk(d: File, prefix: String) {
      for (f in d.listFiles().orEmpty().sortedBy { it.name.lowercase(Locale.ROOT) }) {
        val rel = prefix + f.name.lowercase(Locale.ROOT)
        if (f.isDirectory) {
          md.update("D:$rel\u0000".toByteArray(Charsets.UTF_8))
          walk(f, "$rel/")
        } else {
          md.update("F:$rel:${f.length()}\u0000".toByteArray(Charsets.UTF_8))
          f.inputStream().use { i ->
            val buf = ByteArray(65536)
            while (true) {
              val n = i.read(buf)
              if (n < 0) break
              md.update(buf, 0, n)
            }
          }
        }
      }
    }
    walk(dir, "")
    return md.digest().joinToString("") { "%02x".format(it) }
  }

  private fun zipDir(dir: File, prefix: String, out: ZipOutputStream) {
    for (f in dir.listFiles().orEmpty().sortedBy { it.name }) {
      if (f.isDirectory) {
        out.putNextEntry(ZipEntry("$prefix${f.name}/"))
        out.closeEntry()
        zipDir(f, "$prefix${f.name}/", out)
      } else {
        out.putNextEntry(ZipEntry("$prefix${f.name}"))
        f.inputStream().use { it.copyTo(out) }
        out.closeEntry()
      }
    }
  }

  private fun unzipSafe(zip: File, dest: File) {
    val root = dest.canonicalFile
    var total = 0L
    ZipInputStream(zip.inputStream()).use { zin ->
      while (true) {
        val e = zin.nextEntry ?: break
        val target = File(root, e.name).canonicalFile
        if (!target.path.startsWith(root.path + File.separator)) throw IOException("Bad path in the archive")
        if (e.isDirectory) {
          target.mkdirs()
        } else {
          target.parentFile?.mkdirs()
          target.outputStream().use { o ->
            val buf = ByteArray(65536)
            while (true) {
              val n = zin.read(buf)
              if (n < 0) break
              total += n
              if (total > 1L shl 30) throw IOException("The archive is too large")
              o.write(buf, 0, n)
            }
          }
        }
      }
    }
  }

  internal fun deviceName(): String =
    listOf(Build.MANUFACTURER, Build.MODEL).filter { !it.isNullOrBlank() }.distinct().joinToString(" ").take(80)

  private fun fileSha256(f: File): String {
    val md = MessageDigest.getInstance("SHA-256")
    f.inputStream().use { i ->
      val buf = ByteArray(65536)
      while (true) {
        val n = i.read(buf)
        if (n < 0) break
        md.update(buf, 0, n)
      }
    }
    return md.digest().joinToString("") { "%02x".format(it) }
  }

  private fun sha256Hex(b: ByteArray) =
    MessageDigest.getInstance("SHA-256").digest(b).joinToString("") { "%02x".format(it) }

  // ---- the WebDAV password, kept encrypted by an Android Keystore key ----------------------

  private fun key(): SecretKey {
    val ks = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
    (ks.getKey(KEY_ALIAS, null) as? SecretKey)?.let { return it }
    val gen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore")
    gen.init(KeyGenParameterSpec.Builder(KEY_ALIAS, KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT)
      .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
      .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
      .build())
    return gen.generateKey()
  }

  private fun encrypt(plain: String): String {
    val c = Cipher.getInstance("AES/GCM/NoPadding").apply { init(Cipher.ENCRYPT_MODE, key()) }
    val data = c.doFinal(plain.toByteArray(Charsets.UTF_8))
    return Base64.encodeToString(c.iv, Base64.NO_WRAP) + ":" + Base64.encodeToString(data, Base64.NO_WRAP)
  }

  private fun decrypt(stored: String): String {
    if (stored.isEmpty()) return ""
    val (iv, data) = stored.split(':', limit = 2).map { Base64.decode(it, Base64.NO_WRAP) }
    val c = Cipher.getInstance("AES/GCM/NoPadding").apply {
      init(Cipher.DECRYPT_MODE, key(), GCMParameterSpec(128, iv))
    }
    return String(c.doFinal(data), Charsets.UTF_8)
  }
}
