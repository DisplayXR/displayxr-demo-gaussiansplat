// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The Library's user places on Android: the folders added with "Add folder..." (document
// trees, ACTION_OPEN_DOCUMENT_TREE, with a persisted read permission) and Recent (the scenes
// opened, newest first), kept across restarts in SharedPreferences; and the copies the
// scene loaders read (they need a file path; a document is only a content URI), in the
// app's cache.
//
// The native catalog (cpp/browser/android_places.h) asks for a listing each time the
// Library opens, on its own thread; libraryListing() scans the folders there, never on the
// UI or the render thread. The limits are the desktop's (library_cache.h, read through JNI):
// at most 16 folders, each listed 4 levels deep and at most 1000 scenes; Recent keeps 24.
//
// Copies: one per document, <cache>/library/<key>/<name>, where <key> is the document's
// thumbnail key and <name> its display name made safe (SanitizeDisplayName). They total at
// most 2 GB and never leave the device with less than 1 GB free: before a copy, the oldest
// are removed first (PlanCopyEviction), never the one open. A removed copy of a scene that
// can be read again (it is in an added folder, or its read permission was persisted) is
// copied again when it is next opened; otherwise its Recent entry goes with it.

package com.displayxr.gausssplat_vk_android

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.StatFs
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

    // A scene opened once. `copy` is its file in the cache ("" when there is none now);
    // `persisted`: its own read permission was persisted ("Other files..."); `folder`: it
    // was opened from an added folder.
    data class Recent(
        val uri: String,
        val name: String,
        val size: Long,
        val mtime: Long,
        var copy: String,
        val persisted: Boolean,
        val folder: Boolean,
    )

    // What a document is now: its display name, size (-1 unknown) and modified time (ms, 0 unknown).
    data class DocInfo(val name: String, val size: Long, val mtime: Long)

    private val maxRecent get() = limits.getOrElse(0) { 24 }
    private val maxFolders get() = limits.getOrElse(1) { 16 }
    private val maxDepth get() = limits.getOrElse(2) { 4 }
    private val maxScenes get() = limits.getOrElse(3) { 1000 }

    private val folders = mutableListOf<Folder>()
    private val recent = mutableListOf<Recent>()
    private val copiesDir = File(context.cacheDir, "library")

    // The copy the viewer has open: never evicted.
    @Volatile var openCopy: String = ""

    init {
        load()
        // The old flow kept one picked scene in <files>/picked and wiped it on every pick;
        // copies live in the cache now.
        try { File(context.filesDir, "picked").deleteRecursively() } catch (_: Throwable) {}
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
            val ra = JSONArray(prefs.getString("recent", "[]"))
            for (i in 0 until ra.length()) {
                val o = ra.getJSONObject(i)
                if (recent.size >= maxRecent) break
                recent.add(
                    Recent(
                        o.getString("uri"), o.optString("name"), o.optLong("size", -1), o.optLong("mtime", 0),
                        o.optString("copy"), o.optBoolean("persisted"), o.optBoolean("folder"),
                    )
                )
            }
        } catch (t: Throwable) {
            Log.w(TAG, "library state unreadable, starting empty", t)
            folders.clear()
            recent.clear()
        }
    }

    @Synchronized private fun save() {
        val fa = JSONArray()
        for (f in folders) fa.put(JSONObject().put("uri", f.uri).put("name", f.name))
        val ra = JSONArray()
        for (r in recent) {
            ra.put(
                JSONObject().put("uri", r.uri).put("name", r.name).put("size", r.size).put("mtime", r.mtime)
                    .put("copy", r.copy).put("persisted", r.persisted).put("folder", r.folder)
            )
        }
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putString("folders", fa.toString()).putString("recent", ra.toString()).apply()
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
                releaseIfUnused(tree.toString(), alsoRecent = false)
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
        releaseIfUnused(gone.uri, alsoRecent = false)
    }

    private fun releaseIfUnused(uri: String, alsoRecent: Boolean) {
        synchronized(this) {
            if (folders.any { it.uri == uri }) return
            if (alsoRecent && recent.any { it.uri == uri && it.persisted }) return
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

    // The listing android_places.h parses: Recent, then each folder and its scenes.
    fun listing(): String {
        val fs: List<Folder>
        val rs: List<Recent>
        synchronized(this) {
            fs = folders.toList()
            rs = recent.toList()
        }
        // The folders first: their scan gives each scene's size and modified time now.
        val folderOut = StringBuilder()
        val now = HashMap<String, Pair<Long, Long>>()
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
            folderOut.append("F\t").append(if (available) 1 else 0).append('\t').append(field(f.name)).append('\n')
            // By path, case-insensitively, as the desktop lists a folder.
            scenes.sortBy { it[4].lowercase() }
            for (s in scenes) {
                now[s[0]] = Pair(s[1].toLongOrNull() ?: -1L, s[2].toLongOrNull() ?: 0L)
                folderOut.append("S\t").append(s[0]).append('\t').append(s[1]).append('\t').append(s[2])
                    .append('\t').append(field(s[3])).append('\n')
            }
            Log.i(TAG, "browser: folder ${f.name}: ${scenes.size} scene(s)${if (available) "" else " (unavailable)"}")
        }
        val out = StringBuilder()
        // Recent: a scene that has a copy, or can be read again. One found in a folder takes
        // its size and modified time from the scan, so a file replaced under the same name
        // shows its own picture (the thumbnail key) here too.
        var changed = false
        for (r0 in rs) {
            var r = r0
            val readable = (r.copy.isNotEmpty() && File(r.copy).isFile) || (r.folder && inFolder(r.uri)) ||
                hasPersistedRead(r.uri)
            if (!readable) {
                synchronized(this) { changed = recent.remove(r) || changed }
                continue
            }
            val stamp = now[r.uri]
            if (stamp != null && (stamp.first != r.size || stamp.second != r.mtime)) {
                val updated = r.copy(size = stamp.first, mtime = stamp.second)
                synchronized(this) {
                    val at = recent.indexOf(r)
                    if (at >= 0) {
                        recent[at] = updated
                        changed = true
                    }
                }
                r = updated
            }
            out.append("R\t").append(r.uri).append('\t').append(r.size).append('\t').append(r.mtime)
                .append('\t').append(field(r.name)).append('\n')
        }
        if (changed) save()
        out.append(folderOut)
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
    // thread but the UI's (a copy can be large). Null when it cannot be read or does not
    // fit. `key` is its thumbnail key (the copy's folder); `persisted` / `fromFolder` say
    // how it can be read again later.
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
            dst.setLastModified(System.currentTimeMillis())  // last used: the eviction's order
            note(uri, info, dst.absolutePath, persisted, fromFolder)
            return dst
        }
        if (!makeRoom(if (info.size > 0) info.size else 0L)) {
            Log.w(TAG, "no room for a copy of ${info.name} (${info.size} bytes)")
            return null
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
        note(uri, info, dst.absolutePath, persisted, fromFolder)
        return dst
    }

    // Remove the oldest copies until `incoming` more bytes fit the limits. False if even
    // without every other copy it would not.
    private fun makeRoom(incoming: Long): Boolean {
        val files = (copiesDir.listFiles() ?: emptyArray()).flatMap { d -> (d.listFiles() ?: emptyArray()).filter { it.isFile } }
        val paths = files.map { it.absolutePath }.toTypedArray()
        val bytes = files.map { it.length() }.toLongArray()
        val used = files.map { it.lastModified() }.toLongArray()
        val free = try { StatFs(context.cacheDir.path).availableBytes } catch (_: Throwable) { Long.MAX_VALUE / 4 }
        val maxTotal = copyLimits.getOrElse(0) { 2L shl 30 }
        val minFree = copyLimits.getOrElse(1) { 1L shl 30 }
        val evict = planEviction(paths, bytes, used, incoming, free, maxTotal, minFree, openCopy)
        var total = bytes.sum()
        var freeAfter = free
        for (i in evict) {
            val f = files[i]
            Log.i(TAG, "library: removing the copy ${f.path} (${f.length()} bytes) to make room")
            total -= f.length()
            freeAfter += f.length()
            f.delete()
            f.parentFile?.delete()
            forgetCopy(f.absolutePath)
        }
        return total + incoming <= maxTotal && freeAfter - incoming >= minFree
    }

    // A copy is gone: a scene that can be read again keeps its Recent entry (it is copied
    // again on open); any other entry goes with it.
    @Synchronized private fun forgetCopy(path: String) {
        val it = recent.iterator()
        while (it.hasNext()) {
            val r = it.next()
            if (r.copy != path) continue
            if ((r.folder && inFolder(r.uri)) || (r.persisted && hasPersistedRead(r.uri))) {
                r.copy = ""
            } else {
                it.remove()
            }
        }
        save()
    }

    // `uri` was opened: to the top of Recent (newest first, at most maxRecent).
    private fun note(uri: Uri, info: DocInfo, copy: String, persisted: Boolean, fromFolder: Boolean) {
        val dropped = mutableListOf<Recent>()
        synchronized(this) {
            val old = recent.firstOrNull { it.uri == uri.toString() }
            if (old != null) recent.remove(old)
            recent.add(
                0,
                Recent(
                    uri.toString(), info.name, info.size, info.mtime, copy,
                    persisted || (old?.persisted ?: false), fromFolder || (old?.folder ?: false),
                )
            )
            while (recent.size > maxRecent) dropped.add(recent.removeAt(recent.size - 1))
            save()
        }
        for (r in dropped) {
            if (r.copy.isNotEmpty() && r.copy != openCopy) {
                File(r.copy).delete()
                File(r.copy).parentFile?.delete()
            }
            if (r.persisted) releaseIfUnused(r.uri, alsoRecent = true)
        }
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

    fun isPersisted(uri: String): Boolean = synchronized(this) { recent.any { it.uri == uri && it.persisted } } || hasPersistedRead(uri)

    // A Recent scene's copy, if it still exists: it opens even when the document cannot be
    // read any more (its permission was not kept).
    fun recentCopy(uri: String): Recent? {
        val r = synchronized(this) { recent.firstOrNull { it.uri == uri }?.copy() } ?: return null
        if (r.copy.isEmpty() || !File(r.copy).isFile) return null
        File(r.copy).setLastModified(System.currentTimeMillis())
        return r
    }

    // A Recent scene opened again from its kept copy: to the top of Recent, as any open.
    fun toTop(uri: String) {
        synchronized(this) {
            val i = recent.indexOfFirst { it.uri == uri }
            if (i <= 0) return
            recent.add(0, recent.removeAt(i))
            save()
        }
    }

    // A Recent scene's display name (null when it is not in Recent).
    fun recentName(uri: String): String? = synchronized(this) { recent.firstOrNull { it.uri == uri }?.name }

    // Forget a Recent scene that cannot be read any more, and give back its own read
    // permission (a document deleted after "Other files..." keeps one otherwise).
    fun dropRecent(uri: String) {
        val persisted: Boolean
        synchronized(this) {
            val gone = recent.filter { it.uri == uri }
            if (gone.isEmpty()) return
            recent.removeAll(gone.toSet())
            save()
            persisted = gone.any { it.persisted }
        }
        if (persisted) releaseIfUnused(uri, alsoRecent = true)
    }
}
