package com.izzy2lost.x1box.cloud

import android.content.ContentResolver
import android.net.Uri
import android.provider.DocumentsContract
import android.provider.DocumentsContract.Document
import java.io.File
import java.io.FileNotFoundException
import java.io.IOException
import java.io.InputStream
import java.net.URLDecoder
import java.util.concurrent.TimeUnit
import okhttp3.Credentials
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody
import okhttp3.RequestBody.Companion.asRequestBody
import okhttp3.RequestBody.Companion.toRequestBody
import org.xmlpull.v1.XmlPullParser
import org.xmlpull.v1.XmlPullParserFactory

/**
 * A flat folder of files somewhere off the device that cloud saves go into. Every file is
 * written once and never changed (CloudSaves names each upload uniquely), so a backend only
 * needs list, read and create. A partial upload is harmless: a version counts only once its
 * small metadata file, written after its archive, is there.
 */
internal interface CloudFolder {
  /** The names of the files in the folder. */
  fun names(): Set<String>

  /** The file's bytes into [target]. */
  fun download(name: String, target: File)

  /** A small file's bytes, at most [limit]. */
  fun readSmall(name: String, limit: Int): ByteArray

  /** A new file named [name] with [source]'s bytes. */
  fun upload(name: String, source: File)

  /** A new small file. */
  fun uploadBytes(name: String, bytes: ByteArray)

  /** Removes a file this app made (CloudStates replaces a slot's old versions); gone already is fine. */
  fun delete(name: String)
}

private fun InputStream.readLimited(limit: Int): ByteArray {
  val out = java.io.ByteArrayOutputStream()
  val buf = ByteArray(8192)
  while (true) {
    val n = read(buf)
    if (n < 0) break
    if (out.size() + n > limit) throw IOException("File too large")
    out.write(buf, 0, n)
  }
  return out.toByteArray()
}

/**
 * A folder chosen with Android's folder picker: on the device, or in any app that offers its
 * storage there (Nextcloud, Syncthing-backed folders, a USB drive). The saves go into a
 * subfolder of it.
 */
internal class DocumentTreeFolder(
  private val resolver: ContentResolver,
  private val tree: Uri,
  private val subfolder: String,
) : CloudFolder {
  private var dirId: String? = null
  private val docs = HashMap<String, Uri>()

  private fun dir(): String {
    dirId?.let { return it }
    val rootId = DocumentsContract.getTreeDocumentId(tree)
    val existing = children(rootId).entries.firstOrNull { it.key == subfolder }?.value
    val id = existing?.let(DocumentsContract::getDocumentId) ?: run {
      val root = DocumentsContract.buildDocumentUriUsingTree(tree, rootId)
      val made = DocumentsContract.createDocument(resolver, root, Document.MIME_TYPE_DIR, subfolder)
        ?: throw IOException("The cloud folder can't be created")
      DocumentsContract.getDocumentId(made)
    }
    dirId = id
    return id
  }

  private fun children(parentId: String): Map<String, Uri> {
    val uri = DocumentsContract.buildChildDocumentsUriUsingTree(tree, parentId)
    val out = HashMap<String, Uri>()
    val cursor = resolver.query(uri, arrayOf(Document.COLUMN_DISPLAY_NAME, Document.COLUMN_DOCUMENT_ID),
      null, null, null) ?: throw IOException("The cloud folder is unavailable")
    cursor.use {
      if (it.extras.getBoolean(DocumentsContract.EXTRA_LOADING)) throw IOException("The cloud folder is still loading")
      while (it.moveToNext()) {
        out[it.getString(0)] = DocumentsContract.buildDocumentUriUsingTree(tree, it.getString(1))
      }
    }
    return out
  }

  override fun names(): Set<String> {
    docs.clear()
    docs.putAll(children(dir()))
    return docs.keys.toSet()
  }

  private fun doc(name: String): Uri = docs[name] ?: run { names(); docs[name] }
    ?: throw FileNotFoundException(name)

  override fun download(name: String, target: File) {
    val input = resolver.openInputStream(doc(name)) ?: throw IOException("Can't read $name")
    input.use { i -> target.outputStream().use { i.copyTo(it) } }
  }

  override fun readSmall(name: String, limit: Int): ByteArray {
    val input = resolver.openInputStream(doc(name)) ?: throw IOException("Can't read $name")
    return input.use { it.readLimited(limit) }
  }

  private fun create(name: String): Uri {
    val parent = DocumentsContract.buildDocumentUriUsingTree(tree, dir())
    val uri = DocumentsContract.createDocument(resolver, parent, "application/octet-stream", name)
      ?: throw IOException("Can't create $name")
    /* a provider that renames a clash ("x (1).zip") would hide the file: it must keep its name */
    val shown = resolver.query(uri, arrayOf(Document.COLUMN_DISPLAY_NAME), null, null, null)?.use {
      if (it.moveToFirst()) it.getString(0) else null
    }
    if (shown != null && shown != name) {
      runCatching { DocumentsContract.deleteDocument(resolver, uri) }
      throw IOException("The folder renamed $name to $shown")
    }
    docs[name] = uri
    return uri
  }

  override fun upload(name: String, source: File) {
    val out = resolver.openOutputStream(create(name), "w") ?: throw IOException("Can't write $name")
    out.use { o -> source.inputStream().use { it.copyTo(o) } }
  }

  override fun uploadBytes(name: String, bytes: ByteArray) {
    val out = resolver.openOutputStream(create(name), "w") ?: throw IOException("Can't write $name")
    out.use { it.write(bytes) }
  }

  override fun delete(name: String) {
    val uri = docs[name] ?: run { names(); docs[name] } ?: return
    DocumentsContract.deleteDocument(resolver, uri)
    docs.remove(name)
  }
}

/** A WebDAV folder: Nextcloud, ownCloud, Koofr, pCloud, Yandex Disk, a NAS and so on. */
internal class WebDavFolder(
  baseUrl: String,
  username: String,
  password: String,
  private val subfolder: String,
) : CloudFolder {
  private val base = baseUrl.trimEnd('/') + "/"
  private val auth = Credentials.basic(username, password)
  private val client = OkHttpClient.Builder()
    .connectTimeout(20, TimeUnit.SECONDS)
    .readTimeout(60, TimeUnit.SECONDS)
    .writeTimeout(60, TimeUnit.SECONDS)
    .build()
  private var dirReady = false

  private fun dirUrl() = base + Uri.encode(subfolder) + "/"
  private fun fileUrl(name: String) = dirUrl() + Uri.encode(name)

  private fun request(url: String) = Request.Builder().url(url).header("Authorization", auth)

  private fun execute(req: Request, what: String): okhttp3.Response {
    val resp = client.newCall(req).execute()
    if (resp.code == 401 || resp.code == 403) {
      resp.close()
      throw IOException("The WebDAV server refused the sign-in ($what)")
    }
    return resp
  }

  private fun ensureDir() {
    if (dirReady) return
    val probe = execute(request(dirUrl()).method("PROPFIND", null).header("Depth", "0").build(), "folder")
    probe.use {
      if (it.code == 404) {
        execute(request(dirUrl()).method("MKCOL", null).build(), "create folder").use { made ->
          if (!made.isSuccessful && made.code != 405) throw IOException("Can't create the WebDAV folder: HTTP ${made.code}")
        }
      } else if (!it.isSuccessful) {
        throw IOException("The WebDAV folder is unavailable: HTTP ${it.code}")
      }
    }
    dirReady = true
  }

  /** Lists the folder; also the connection test. */
  override fun names(): Set<String> {
    ensureDir()
    val body = "<?xml version=\"1.0\"?><d:propfind xmlns:d=\"DAV:\"><d:prop><d:resourcetype/></d:prop></d:propfind>"
      .toRequestBody("application/xml".toMediaType())
    val resp = execute(request(dirUrl()).method("PROPFIND", body).header("Depth", "1").build(), "list")
    resp.use {
      if (!it.isSuccessful) throw IOException("Can't list the WebDAV folder: HTTP ${it.code}")
      val parser = XmlPullParserFactory.newInstance().apply { isNamespaceAware = true }.newPullParser()
      parser.setInput(it.body!!.charStream())
      val out = HashSet<String>()
      var inHref = false
      while (parser.next() != XmlPullParser.END_DOCUMENT) {
        when (parser.eventType) {
          XmlPullParser.START_TAG -> inHref = parser.name == "href"
          XmlPullParser.END_TAG -> inHref = false
          XmlPullParser.TEXT -> if (inHref) {
            val path = parser.text.trim().trimEnd('/')
            val name = URLDecoder.decode(path.substringAfterLast('/'), "UTF-8")
            if (name.isNotEmpty() && name != subfolder) out += name
          }
        }
      }
      return out
    }
  }

  override fun download(name: String, target: File) {
    execute(request(fileUrl(name)).get().build(), "download").use {
      if (!it.isSuccessful) throw IOException("Can't download $name: HTTP ${it.code}")
      it.body!!.byteStream().use { i -> target.outputStream().use { o -> i.copyTo(o) } }
    }
  }

  override fun readSmall(name: String, limit: Int): ByteArray =
    execute(request(fileUrl(name)).get().build(), "download").use {
      if (!it.isSuccessful) throw IOException("Can't download $name: HTTP ${it.code}")
      it.body!!.byteStream().use { i -> i.readLimited(limit) }
    }

  private fun put(name: String, body: RequestBody) {
    ensureDir()
    execute(request(fileUrl(name)).put(body).build(), "upload").use {
      if (!it.isSuccessful) throw IOException("Can't upload $name: HTTP ${it.code}")
    }
  }

  override fun upload(name: String, source: File) =
    put(name, source.asRequestBody("application/zip".toMediaType()))

  override fun uploadBytes(name: String, bytes: ByteArray) =
    put(name, bytes.toRequestBody("application/json".toMediaType()))

  override fun delete(name: String) {
    execute(request(fileUrl(name)).delete().build(), "delete").use {
      if (!it.isSuccessful && it.code != 404) throw IOException("Can't delete $name: HTTP ${it.code}")
    }
  }
}
