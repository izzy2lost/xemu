package com.izzy2lost.x1box

import android.content.Context
import android.net.Uri
import android.provider.DocumentsContract
import androidx.documentfile.provider.DocumentFile
import java.io.File
import java.util.Locale

/**
 * Split disc images: name.1.iso, name.2.iso ... (also .xiso, .cci, .cso, .zso), cut so
 * each file fits FATX's 4 GiB limit. The library lists the first part alone; the cores
 * get the parts after it from here.
 */
object DiscParts {
  private val SPLIT = Regex("^(.+)\\.(\\d{1,2})\\.(iso|xiso|cci|cso|zso)$", RegexOption.IGNORE_CASE)
  private const val MAX_PARTS = 16
  private val IMAGE_EXT = Regex("\\.(iso|xiso|cci|cso|zso|chd|bin)$", RegexOption.IGNORE_CASE)

  /** n for "stem.<n>.ext", else 0. */
  fun splitIndex(name: String): Int =
    SPLIT.matchEntire(name)?.groupValues?.get(2)?.toIntOrNull() ?: 0

  /** A part after the first: the library hides it. */
  fun isLaterPart(name: String): Boolean = splitIndex(name) > 1

  /** "Game.1.cci" -> "Game.cci", anything else as it is. */
  fun withoutPartNumber(name: String): String {
    val m = SPLIT.matchEntire(name) ?: return name
    return "${m.groupValues[1]}.${m.groupValues[3]}"
  }

  private fun partName(firstName: String, n: Int): String? {
    val m = SPLIT.matchEntire(firstName) ?: return null
    return "${m.groupValues[1]}.$n.${m.groupValues[3]}"
  }

  fun displayName(context: Context, uri: Uri): String? =
    if (uri.scheme == "file") uri.path?.let { File(it).name }
    else runCatching { DocumentFile.fromSingleUri(context, uri)?.name }.getOrNull()

  /**
   * The parts after uri's (stem.2.ext ...) when uri is a split image's first part, in
   * order; empty for anything else, or when its folder can't be listed (a file picked on
   * its own, outside a granted folder).
   */
  fun laterParts(context: Context, uri: Uri): List<Uri> {
    /* Most providers' document ids end with the file's name: skip the name query
     * for an image that plainly isn't a first part. */
    uri.lastPathSegment?.substringAfterLast('/')?.let { tail ->
      if (IMAGE_EXT.containsMatchIn(tail) && splitIndex(tail) != 1) return emptyList()
    }
    val name = displayName(context, uri) ?: return emptyList()
    if (splitIndex(name) != 1) return emptyList()
    if (uri.scheme == "file") {
      val dir = uri.path?.let { File(it).parentFile } ?: return emptyList()
      return collect(name) { part -> File(dir, part).takeIf { it.isFile }?.let(Uri::fromFile) }
    }
    val siblings = runCatching { siblingsByName(context, uri) }.getOrNull() ?: return emptyList()
    return collect(name) { part -> siblings[part.lowercase(Locale.ROOT)] }
  }

  /** The names the parts after a first part's would have (stem.2.ext ...), in order. */
  fun laterPartNames(firstName: String): List<String> =
    (2..MAX_PARTS).mapNotNull { n -> partName(firstName, n) }

  private fun collect(firstName: String, find: (String) -> Uri?): List<Uri> {
    val out = ArrayList<Uri>()
    for (part in laterPartNames(firstName)) {
      out.add(find(part) ?: break)
    }
    return out
  }

  /** The files beside a document in a granted folder tree, by lower-case name. */
  private fun siblingsByName(context: Context, uri: Uri): Map<String, Uri>? {
    if (!DocumentsContract.isDocumentUri(context, uri)) return null
    val isTree = uri.pathSegments.firstOrNull() == "tree"
    if (!isTree) return null
    val docId = DocumentsContract.getDocumentId(uri)
    val parentId = runCatching {
      DocumentsContract.findDocumentPath(context.contentResolver, uri)?.path
        ?.takeIf { it.size >= 2 }?.let { it[it.size - 2] }
    }.getOrNull() ?: when {
      docId.contains('/') -> docId.substringBeforeLast('/')
      docId.contains(':') -> docId.substringBefore(':') + ":"
      else -> return null
    }
    val children = DocumentsContract.buildChildDocumentsUriUsingTree(uri, parentId)
    val out = HashMap<String, Uri>()
    context.contentResolver.query(
      children,
      arrayOf(DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME),
      null, null, null,
    )?.use { c ->
      while (c.moveToNext()) {
        val id = c.getString(0) ?: continue
        val childName = c.getString(1) ?: continue
        out[childName.lowercase(Locale.ROOT)] = DocumentsContract.buildDocumentUriUsingTree(uri, id)
      }
    }
    return out
  }
}
