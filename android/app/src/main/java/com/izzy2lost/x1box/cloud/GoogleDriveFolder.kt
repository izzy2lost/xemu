package com.izzy2lost.x1box.cloud

import android.accounts.Account
import android.content.Context
import com.google.android.gms.auth.api.identity.AuthorizationRequest
import com.google.android.gms.auth.api.identity.AuthorizationResult
import com.google.android.gms.auth.api.identity.Identity
import com.google.android.gms.common.api.Scope
import com.google.android.gms.tasks.Tasks
import java.io.File
import java.io.FileNotFoundException
import java.io.IOException
import java.util.concurrent.TimeUnit
import okhttp3.HttpUrl
import okhttp3.HttpUrl.Companion.toHttpUrl
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody
import okhttp3.RequestBody.Companion.asRequestBody
import okhttp3.RequestBody.Companion.toRequestBody
import okhttp3.Response
import org.json.JSONObject

/**
 * Google Drive, through its REST API with the drive.file scope: the app sees only the files
 * it made itself, here a "x1box-saves" folder in the user's My Drive, and nothing else of
 * theirs. Any install of this app signed in to the same account sees the same files.
 */
internal object GoogleDrive {
  const val SCOPE = "https://www.googleapis.com/auth/drive.file"

  /** Status code of an OAuth client that isn't registered for this package and signature. */
  const val DEVELOPER_ERROR = 10

  fun request(email: String?): AuthorizationRequest =
    AuthorizationRequest.builder()
      .setRequestedScopes(listOf(Scope(SCOPE)))
      .apply { if (!email.isNullOrEmpty()) setAccount(Account(email, "com.google")) }
      .build()

  /**
   * A token without any UI, for syncs in the background. It throws when the user has to sign
   * in again (access revoked, account removed): the save manager's Google Drive button does that.
   */
  fun token(context: Context, email: String?): String {
    val result: AuthorizationResult = Tasks.await(
      Identity.getAuthorizationClient(context).authorize(request(email)), 30, TimeUnit.SECONDS)
    if (result.hasResolution()) throw IOException("Google Drive needs you to sign in again (Save Manager > Cloud Saves)")
    return result.accessToken ?: throw IOException("Google Drive gave no access token")
  }

  /** The signed-in account's address, for the UI and to sign in to that same account later. */
  fun email(token: String): String? = runCatching {
    GoogleDriveFolder.client.newCall(
      Request.Builder().url("https://www.googleapis.com/drive/v3/about?fields=user(emailAddress)")
        .header("Authorization", "Bearer $token").build(),
    ).execute().use {
      if (!it.isSuccessful) return null
      JSONObject(it.body!!.string()).optJSONObject("user")?.optString("emailAddress")?.ifEmpty { null }
    }
  }.getOrNull()
}

internal class GoogleDriveFolder(
  private val token: String,
  private val folderName: String,
) : CloudFolder {
  /*
   * Two devices that connect at the same moment can each make the folder. Each is listed, so
   * no upload is lost; new files go into the oldest.
   */
  private var folders: List<String>? = null
  private val ids = HashMap<String, String>()

  private fun call(req: Request.Builder, what: String): Response {
    val resp = client.newCall(req.header("Authorization", "Bearer $token").build()).execute()
    if (resp.isSuccessful) return resp
    val code = resp.code
    val detail = runCatching { resp.body?.string()?.let { JSONObject(it).getJSONObject("error").optString("message") } }
      .getOrNull().orEmpty()
    resp.close()
    throw when (code) {
      401 -> IOException("Google Drive refused the sign-in ($what); try again shortly")
      403 -> IOException("Google Drive refused $what: ${detail.ifEmpty { "HTTP 403" }}")
      404 -> FileNotFoundException(what)
      else -> IOException("Google Drive: $what failed, HTTP $code ${detail}".trim())
    }
  }

  private fun files(): HttpUrl.Builder = "$API/files".toHttpUrl().newBuilder()
    .addQueryParameter("spaces", "drive")

  private fun query(q: String, fields: String, order: String? = null): List<JSONObject> {
    val out = ArrayList<JSONObject>()
    var page: String? = null
    do {
      val url = files().addQueryParameter("q", q)
        .addQueryParameter("fields", "nextPageToken,files($fields)")
        .addQueryParameter("pageSize", "1000")
        .apply {
          if (order != null) addQueryParameter("orderBy", order)
          if (page != null) addQueryParameter("pageToken", page)
        }.build()
      call(Request.Builder().url(url).get(), "list").use {
        val json = JSONObject(it.body!!.string())
        val list = json.optJSONArray("files")
        if (list != null) for (i in 0 until list.length()) out += list.getJSONObject(i)
        page = json.optString("nextPageToken").ifEmpty { null }
      }
    } while (page != null)
    return out
  }

  private fun folders(): List<String> {
    folders?.let { return it }
    val found = query(
      "name = '${folderName.replace("'", "\\'")}' and mimeType = '$FOLDER_TYPE' and trashed = false",
      "id", order = "createdTime",
    ).map { it.getString("id") }
    val list = found.ifEmpty {
      val meta = JSONObject().put("name", folderName).put("mimeType", FOLDER_TYPE)
      val made = call(Request.Builder().url(files().addQueryParameter("fields", "id").build())
        .post(meta.toString().toRequestBody(JSON)), "create the folder").use {
        JSONObject(it.body!!.string()).getString("id")
      }
      listOf(made)
    }
    folders = list
    return list
  }

  /** Lists the folder; also the connection test. */
  override fun names(): Set<String> {
    val parents = folders().joinToString(" or ") { "'$it' in parents" }
    ids.clear()
    for (f in query("($parents) and trashed = false", "id,name")) {
      ids.putIfAbsent(f.getString("name"), f.getString("id"))
    }
    return ids.keys.toSet()
  }

  private fun id(name: String): String = ids[name] ?: run { names(); ids[name] } ?: throw FileNotFoundException(name)

  private fun media(name: String) =
    Request.Builder().url(files().addPathSegment(id(name)).addQueryParameter("alt", "media").build()).get()

  override fun download(name: String, target: File) {
    call(media(name), "download $name").use { r ->
      r.body!!.byteStream().use { i -> target.outputStream().use { i.copyTo(it) } }
    }
  }

  override fun readSmall(name: String, limit: Int): ByteArray =
    call(media(name), "download $name").use { r ->
      val body = r.body!!
      if (body.contentLength() > limit) throw IOException("File too large")
      body.byteStream().use { input ->
        val out = java.io.ByteArrayOutputStream()
        val buf = ByteArray(8192)
        while (true) {
          val n = input.read(buf)
          if (n < 0) break
          if (out.size() + n > limit) throw IOException("File too large")
          out.write(buf, 0, n)
        }
        out.toByteArray()
      }
    }

  /** A resumable upload in one go: a session first, then the bytes, so any size works. */
  private fun create(name: String, body: RequestBody) {
    val meta = JSONObject().put("name", name)
      .put("parents", org.json.JSONArray().put(folders().first()))
    val session = "$UPLOAD/files".toHttpUrl().newBuilder()
      .addQueryParameter("uploadType", "resumable").addQueryParameter("fields", "id").build()
    val location = call(Request.Builder().url(session).post(meta.toString().toRequestBody(JSON)),
      "upload $name").use { it.header("Location") } ?: throw IOException("Google Drive gave no upload address")
    val id = call(Request.Builder().url(location).put(body), "upload $name").use {
      JSONObject(it.body!!.string()).getString("id")
    }
    ids[name] = id
  }

  override fun upload(name: String, source: File) =
    create(name, source.asRequestBody("application/zip".toMediaType()))

  override fun uploadBytes(name: String, bytes: ByteArray) =
    create(name, bytes.toRequestBody(JSON))

  /* drive.file lets the app delete the files it made */
  override fun delete(name: String) {
    val id = ids[name] ?: run { names(); ids[name] } ?: return
    try {
      call(Request.Builder().url(files().addPathSegment(id).build()).delete(), "delete $name").close()
    } catch (_: FileNotFoundException) {
    }
    ids.remove(name)
  }

  companion object {
    private const val API = "https://www.googleapis.com/drive/v3"
    private const val UPLOAD = "https://www.googleapis.com/upload/drive/v3"
    private const val FOLDER_TYPE = "application/vnd.google-apps.folder"
    private val JSON = "application/json; charset=utf-8".toMediaType()

    val client: OkHttpClient = OkHttpClient.Builder()
      .connectTimeout(20, TimeUnit.SECONDS)
      .readTimeout(60, TimeUnit.SECONDS)
      .writeTimeout(60, TimeUnit.SECONDS)
      .build()
  }
}
