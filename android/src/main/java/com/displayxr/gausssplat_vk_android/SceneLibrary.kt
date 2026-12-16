// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The Library's user places on Android: the folders added with "Add folder..." (document
// trees, ACTION_OPEN_DOCUMENT_TREE, with a persisted read permission), kept across restarts
// in SharedPreferences; and the copies the scene loaders read (they need a file path; a
// document is only a content URI), in the app's cache.
//
// The native catalog (cpp/browser/android_places.h) asks for a listing each time the
// Library opens, on its own thread; libraryListing() scans the folders there, never on the
// UI or the render thread. The limits are the desktop's (library_cache.h, read through JNI):
// at most 16 folders, each listed 4 levels deep and at most 1000 scenes.
//
// Copies: one per document, <cache>/library/<key>/<name>, where <key> is the document's
// thumbnail key and <name> its display name made safe (SanitizeDisplayName).

package com.displayxr.gausssplat_vk_android

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import android.util.Log
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

class SceneLibrary(
    private val context: Context,
    // Native helpers (main.cpp), so both sides use one implementation: the limits, the safe
    // file name, the eviction plan and the thumbnail key.
    private val limits: IntArray,         // maxRecent, maxFolders, maxDepth, maxScenes
    private val copyLimits: LongArray,    // maxCopyBytes, minFreeBytes
    private val sanitize: (String) -> String,
    private val planEviction: (Array<String>, LongArray, LongArray, Long, Long, Long, Long, String) -> IntArray,
) {
    companion object {
        private const val TAG = "gausssplat_vk_android"
        private const val PREFS = "scene_library"
        private val EXTENSIONS = listOf("ply", "spz", "sog")  // desktop_places.cpp's kExtensions

        // A scene file, by its name's extension.
        fun isScene(name: String): Boolean = name.substringAfterLast('.', "").lowercase() in EXTENSIONS

        // A name for one listing field: no tabs or line breaks.
        private fun field(s: String): String = s.replace('\t', ' ').replace('\n', ' ').replace('\r', ' ')
    }

    data class Folder(val uri: String, val name: String)

    // What a document is now: its display name, size (-1 unknown) and modified time (ms, 0 unknown).
    data class DocInfo(val name: String, val size: Long, val mtime: Long)

    private val maxFolders get() = limits.getOrElse(1) { 16 }
    private val maxDepth get() = limits.getOrElse(2) { 4 }
    private val maxScenes get() = limits.getOrElse(3) { 1000 }

    private val folders = mutableListOf<Folder>()
    private val copiesDir = File(context.cacheDir, "library")

    init {
        load()
    }

    // ── State ───────────────────────────────────────────────────────────────

    @Synchronized private fun load() {
        val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        try {
            val fa = JSONArray(prefs.getString("folders", "[]"))
            for (i in 0 until fa.length()) {
                val o = fa.getJSONObject(i)
                if (folders.size < maxFolders) folders.add(Folder(o.getString("uri"), o.optString("name")))
            }
        } catch (t: Throwable) {
            Log.w(TAG, "library state unreadable, starting empty", t)
            folders.clear()
        }
    }

    @Synchronized private fun save() {
        val fa = JSONArray()
        for (f in folders) fa.put(JSONObject().put("uri", f.uri).put("name", f.name))
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putString("folders", fa.toString()).apply()
    }

    private fun hasPersistedRead(uri: String): Boolean = try {
        context.contentResolver.persistedUriPermissions.any { it.uri.toString() == uri && it.isReadPermission }
    } catch (_: Throwable) {
        false
    }

    // ── Folders ─────────────────────────────────────────────────────────────

    // A tree the user picked: persist the read permission and add it. Returns its index in
    // the list (an existing one keeps its place), or -1 (too many, or no permission).
    fun addFolder(tree: Uri): Int {
        try {
            context.contentResolver.takePersistableUriPermission(tree, Intent.FLAG_GRANT_READ_URI_PERMISSION)
        } catch (t: Throwable) {
            Log.w(TAG, "no lasting read permission for $tree", t)
            return -1
        }
        val name = treeName(tree)
        synchronized(this) {
            val at = folders.indexOfFirst { it.uri == tree.toString() }
            if (at >= 0) return at
            if (folders.size >= maxFolders) {
                Log.w(TAG, "folder not added: already $maxFolders")
                releaseIfUnused(tree.toString())
                return -1
            }
            folders.add(Folder(tree.toString(), name))
            save()
            return folders.size - 1
        }
    }

    // Forget the folder at `index` (the folder itself is not touched) and its permission.
    fun removeFolder(index: Int) {
        val gone: Folder
        synchronized(this) {
            if (index < 0 || index >= folders.size) return
            gone = folders.removeAt(index)
            save()
        }
        releaseIfUnused(gone.uri)
    }

    private fun releaseIfUnused(uri: String) {
        synchronized(this) {
            if (folders.any { it.uri == uri }) return
        }
        try {
            context.contentResolver.releasePersistableUriPermission(Uri.parse(uri), Intent.FLAG_GRANT_READ_URI_PERMISSION)
        } catch (_: Throwable) {
        }
    }

    private fun treeName(tree: Uri): String {
        try {
            val doc = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree))
            context.contentResolver.query(doc, arrayOf(DocumentsContract.Document.COLUMN_DISPLAY_NAME), null, null, null)?.use { c ->
                if (c.moveToFirst() && !c.isNull(0)) return c.getString(0)
            }
        } catch (_: Throwable) {
        }
        return (tree.lastPathSegment ?: "Folder").substringAfterLast(':').substringAfterLast('/').ifEmpty { "Folder" }
    }

    // ── Listing (the native catalog's thread) ───────────────────────────────

    // The listing android_places.h parses: each folder and its scenes.
    fun listing(): String {
        val fs = synchronized(this) { folders.toList() }
        val out = StringBuilder()
        for (f in fs) {
            val scenes = mutableListOf<Array<String>>()
            val tree = Uri.parse(f.uri)
            var available = hasPersistedRead(f.uri)
            if (available) {
                available = try {
                    scan(tree, DocumentsContract.getTreeDocumentId(tree), "", 0, scenes)
                } catch (t: Throwable) {
                    Log.w(TAG, "folder ${f.name} unavailable", t)
                    false
                }
            }
            out.append("F\t").append(if (available) 1 else 0).append('\t').append(field(f.name)).append('\n')
            // By path, case-insensitively, as the desktop lists a folder.
            scenes.sortBy { it[4].lowercase() }
            for (s in scenes) {
                out.append("S\t").append(s[0]).append('\t').append(s[1]).append('\t').append(s[2])
                    .append('\t').append(field(s[3])).append('\n')
            }
            Log.i(TAG, "browser: folder ${f.name}: ${scenes.size} scene(s)${if (available) "" else " (unavailable)"}")
        }
        return out.toString()
    }

    // The scenes under `docId`, `level` levels below the folder (the folder is level 0), at
    // most maxScenes; hidden entries skipped. Each: uri, size, mtime, name, relative path.
    // False if the folder cannot be read at all.
    private fun scan(tree: Uri, docId: String, rel: String, level: Int, out: MutableList<Array<String>>): Boolean {
        val children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, docId)
        val cols = arrayOf(
            DocumentsContract.Document.COLUMN_DOCUMENT_ID,
            DocumentsContract.Document.COLUMN_DISPLAY_NAME,
            DocumentsContract.Document.COLUMN_MIME_TYPE,
            DocumentsContract.Document.COLUMN_SIZE,
            DocumentsContract.Document.COLUMN_LAST_MODIFIED,
        )
        val subdirs = mutableListOf<Pair<String, String>>()
        val cursor = context.contentResolver.query(children, cols, null, null, null) ?: return level > 0
        cursor.use { c ->
            while (c.moveToNext() && out.size < maxScenes) {
                val id = c.getString(0) ?: continue
                val name = c.getString(1) ?: continue
                if (name.startsWith(".")) continue
                if (c.getString(2) == DocumentsContract.Document.MIME_TYPE_DIR) {
                    if (level < maxDepth - 1) subdirs.add(id to "$rel$name/")
                } else if (isScene(name)) {
                    val size = if (c.isNull(3)) -1L else c.getLong(3)
                    val mtime = if (c.isNull(4)) 0L else c.getLong(4)
                    val uri = DocumentsContract.buildDocumentUriUsingTree(tree, id).toString()
                    out.add(arrayOf(uri, size.toString(), mtime.toString(), name, "$rel$name"))
                }
            }
        }
        for ((id, sub) in subdirs) {
            if (out.size >= maxScenes) break
            try { scan(tree, id, sub, level + 1, out) } catch (_: Throwable) {}
        }
        return true
    }

    // ── Opening ─────────────────────────────────────────────────────────────

    fun info(uri: Uri): DocInfo? {
        var name: String? = null
        var size = -1L
        var mtime = 0L
        try {
            context.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE), null, null, null)?.use { c ->
                if (c.moveToFirst()) {
                    name = c.getString(0)
                    if (!c.isNull(1)) size = c.getLong(1)
                }
            } ?: return null
        } catch (_: Throwable) {
            return null
        }
        // Not every provider has a modified time; the size alone then tells a replaced
        // document from the old one.
        try {
            context.contentResolver.query(uri, arrayOf(DocumentsContract.Document.COLUMN_LAST_MODIFIED), null, null, null)?.use { c ->
                if (c.moveToFirst() && !c.isNull(0)) mtime = c.getLong(0)
            }
        } catch (_: Throwable) {
        }
        val fallback = (uri.lastPathSegment ?: "scene.ply").substringAfterLast('/').substringAfterLast(':')
        return DocInfo(name ?: fallback, size, mtime)
    }

    // A file to load for `uri`: its copy, made now if there is none (or it is stale). Any
    // thread but the UI's (a copy can be large). Null when it cannot be read. `key` is its
    // thumbnail key (the copy's folder).
    fun copyFor(uri: Uri, info: DocInfo, key: String, persisted: Boolean, fromFolder: Boolean): File? {
        val dir = File(copiesDir, key)
        val dst = File(dir, sanitize(info.name))
        // No name can leave the cache: the copy's folder must be the one asked for.
        val canonicalDir = dir.canonicalFile
        if (dst.canonicalFile.parentFile != canonicalDir || canonicalDir.parentFile != copiesDir.canonicalFile) {
            Log.e(TAG, "refused a copy outside the cache: ${dst.path}")
            return null
        }
        if (dst.isFile && (info.size < 0 || dst.length() == info.size)) {
            return dst
        }
        dir.mkdirs()
        val tmp = File(dir, dst.name + ".part")
        try {
            context.contentResolver.openInputStream(uri)?.use { input ->
                tmp.outputStream().use { output -> input.copyTo(output) }
            } ?: return null
            if (!tmp.renameTo(dst)) {
                dst.delete()
                if (!tmp.renameTo(dst)) return null
            }
        } catch (t: Throwable) {
            Log.e(TAG, "copy of ${info.name} failed", t)
            tmp.delete()
            return null
        } finally {
            if (tmp.exists()) tmp.delete()
        }
        return dst
    }

    // Was `uri` opened from an added folder (a scene under one of the trees)?
    fun inFolder(uri: String): Boolean {
        val fs = synchronized(this) { folders.toList() }
        return try {
            val u = Uri.parse(uri)
            if (!DocumentsContract.isTreeUri(u)) return false
            val treeId = DocumentsContract.getTreeDocumentId(u)
            fs.any { DocumentsContract.getTreeDocumentId(Uri.parse(it.uri)) == treeId && Uri.parse(it.uri).authority == u.authority }
        } catch (_: Throwable) {
            false
        }
    }
}
