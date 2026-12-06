package org.beam.android

import android.content.Context
import android.content.Intent
import android.database.Cursor
import android.database.sqlite.SQLiteDatabase
import android.database.sqlite.SQLiteOpenHelper
import android.icu.lang.UCharacter
import android.net.Uri
import android.os.ParcelFileDescriptor
import android.provider.DocumentsContract
import android.provider.DocumentsContract.Document
import androidx.core.content.contentValuesOf
import androidx.core.database.sqlite.transaction
import androidx.core.net.toUri
import java.io.File
import java.security.MessageDigest
import java.text.Normalizer
import java.util.UUID

private const val PREFIX = ".beam-sync-"
private const val GRANT =
  Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION

internal fun folderSyncDecision(incoming: String, current: String?, baseline: String?): Int =
  when {
    current == incoming -> 3
    current == null && baseline == null -> 1
    current != null && current == baseline -> 2
    else -> 4
  }

internal class FolderSync(private val context: Context) : AutoCloseable {
  data class Target(val name: String, val peer: String, val tree: Uri, val scope: String)

  private data class Doc(val uri: Uri, val name: String, val directory: Boolean)

  private data class Pending(
    val path: String,
    val stage: String,
    val backup: String,
    val previous: String?,
    val incoming: String,
  )

  private class PathName(val spelling: String) {
    val children by lazy { mutableMapOf<String, PathName>() }
  }

  private data class Backup(val path: String, val name: String, val digest: String)

  private class Collision(message: String) : IllegalStateException(message)

  private val resolver = context.contentResolver
  private val store =
    object : SQLiteOpenHelper(context, "folder-sync.db", null, 1) {
      override fun onCreate(db: SQLiteDatabase) {
        db.execSQL("CREATE TABLE targets (name TEXT PRIMARY KEY, peer TEXT, tree TEXT, scope TEXT)")
        db.execSQL(
          "CREATE TABLE baseline (scope TEXT, path TEXT, digest TEXT, PRIMARY KEY(scope,path))"
        )
        db.execSQL(
          "CREATE TABLE pending (scope TEXT PRIMARY KEY, path TEXT, stage TEXT, backup TEXT, previous TEXT, incoming TEXT)"
        )
        db.execSQL(
          "CREATE TABLE backups (scope TEXT, path TEXT, name TEXT PRIMARY KEY, digest TEXT)"
        )
        db.execSQL("CREATE INDEX backup_path ON backups(scope,path)")
      }

      override fun onUpgrade(db: SQLiteDatabase, oldVersion: Int, newVersion: Int) =
        error("Unsupported folder sync database version")
    }
  private val db
    get() = store.writableDatabase

  private val fields =
    arrayOf(Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE)

  // Only the receiver worker reads or writes these fields.
  private lateinit var active: Target
  private lateinit var activeRoot: Doc
  private var manifest = PathName("")
  private var manifestNodes = 0
  private val directoryCache = mutableMapOf<Uri, Map<String, Doc?>>()
  private var token = 0L

  private fun row(cursor: Cursor) =
    Target(
      cursor.getString(0),
      cursor.getString(1),
      cursor.getString(2).toUri(),
      cursor.getString(3),
    )

  fun targets(): List<Target> =
    db.rawQuery("SELECT name,peer,tree,scope FROM targets ORDER BY name", null).use {
      buildList { while (it.moveToNext()) add(row(it)) }
    }

  private fun target(name: String): Target? =
    db.rawQuery("SELECT name,peer,tree,scope FROM targets WHERE name=?", arrayOf(name)).use {
      if (it.moveToFirst()) row(it) else null
    }

  @Synchronized
  fun bind(name: String, fingerprint: String, tree: Uri, flags: Int) {
    require(Regex("[a-z][a-z0-9_-]{0,62}").matches(name)) {
      "Use a destination name such as obsidian"
    }
    require(Regex("[0-9a-f]{64}").matches(fingerprint)) { "Choose a paired device" }
    require(
      tree.authority == "com.android.externalstorage.documents" && DocumentsContract.isTreeUri(tree)
    ) {
      "Choose a folder in this device’s shared storage"
    }
    require(flags and GRANT == GRANT) { "Beam needs read and write access to the folder" }
    val id = key(DocumentsContract.getTreeDocumentId(tree))
    require(id.substringAfter(':', "").isNotEmpty()) { "Choose a subfolder" }
    val old = target(name)
    val same = old != null && old.tree == tree && old.peer == fingerprint
    check(old == null || same || (pending(old) == null && backups(old).isEmpty())) {
      "Recover the existing destination and move its previous versions before changing it"
    }
    val others = targets().filter { it.name != name }
    check(others.size < 32) { "Beam supports up to 32 sync destinations" }
    require(
      others.none {
        val other = key(DocumentsContract.getTreeDocumentId(it.tree))
        id == other || id.startsWith("$other/") || other.startsWith("$id/")
      }
    ) {
      "This folder overlaps another sync destination"
    }
    val hadGrant = hasGrant(tree)
    resolver.takePersistableUriPermission(tree, GRANT)
    try {
      check(root(tree).directory) { "The chosen location is not a folder" }
      db.replaceOrThrow(
        "targets",
        null,
        contentValuesOf(
          "name" to name,
          "peer" to fingerprint,
          "tree" to tree.toString(),
          "scope" to if (same) checkNotNull(old).scope else UUID.randomUUID().toString(),
        ),
      )
    } catch (failure: Exception) {
      if (!hadGrant) runCatching { resolver.releasePersistableUriPermission(tree, GRANT) }
      throw failure
    }
    if (old != null && !same) {
      db.delete("baseline", "scope=?", arrayOf(old.scope))
      if (old.tree != tree)
        runCatching { resolver.releasePersistableUriPermission(old.tree, GRANT) }
    }
  }

  @Synchronized
  fun remove(name: String) {
    val old = target(name) ?: return
    check(pending(old) == null && backups(old).isEmpty()) {
      "Recover pending updates and move previous versions before removing this destination"
    }
    db.delete("targets", "name=?", arrayOf(name))
    db.delete("baseline", "scope=?", arrayOf(old.scope))
    runCatching { resolver.releasePersistableUriPermission(old.tree, GRANT) }
  }

  fun recovery(target: Target): List<String> = buildList {
    pending(target)?.let { add("Pending: " + it.path + " · " + hiddenPath(it.path, it.backup)) }
    backups(target, limit = true).forEach { add(hiddenPath(it.path, it.name)) }
  }

  private fun hiddenPath(path: String, hidden: String) =
    path.substringBeforeLast('/', "").let { if (it.isEmpty()) hidden else "$it/$hidden" }

  @Synchronized
  fun clearMissingBackups(selected: Target) {
    requireGrant(selected)
    val directory = root(selected.tree)
    for (backup in backups(selected)) {
      val parent = parent(directory, backup.path, false, false)
      if (parent == null || child(parent, backup.name, false) == null)
        db.delete("backups", "name=?", arrayOf(backup.name))
    }
  }

  private fun backups(target: Target, path: String? = null, limit: Boolean = false): List<Backup> {
    val query = "SELECT path,name,digest FROM backups WHERE scope=?"
    val (sql, args) =
      if (path == null) query to arrayOf(target.scope)
      else "$query AND path=?" to arrayOf(target.scope, path)
    return db.rawQuery(sql + " ORDER BY path" + if (limit) " LIMIT 50" else "", args).use {
      buildList {
        while (it.moveToNext()) add(Backup(it.getString(0), it.getString(1), it.getString(2)))
      }
    }
  }

  private fun hasGrant(tree: Uri) =
    resolver.persistedUriPermissions.any {
      it.uri == tree && it.isReadPermission && it.isWritePermission
    }

  private fun requireGrant(selected: Target) {
    check(target(selected.name) == selected && hasGrant(selected.tree)) {
      "Folder access was changed. Re-select the destination in Beam."
    }
  }

  private fun key(name: String): String =
    Normalizer.normalize(
      UCharacter.foldCase(Normalizer.normalize(name, Normalizer.Form.NFC), true),
      Normalizer.Form.NFC,
    )

  private fun root(tree: Uri) =
    doc(
      DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree))
    )

  private fun doc(uri: Uri): Doc =
    checkNotNull(resolver.query(uri, fields, null, null, null)) {
        "Cannot read the selected folder"
      }
      .use {
        check(it.moveToFirst()) { "The selected document no longer exists" }
        Doc(uri, it.getString(1), it.getString(2) == Document.MIME_TYPE_DIR)
      }

  private fun child(parent: Doc, name: String, cached: Boolean): Doc? {
    val index =
      if (cached) {
        directoryCache.getOrPut(parent.uri) {
          children(parent).also { loaded ->
            if (loaded.size + directoryCache.values.sumOf { it.size } > 50000)
              directoryCache.clear()
          }
        }
      } else children(parent)
    val normalized = key(name)
    if (!index.containsKey(normalized)) return null
    val found = index[normalized]
    if (found == null || found.name != name)
      throw Collision("Destination already has a name equivalent to $name")
    return found
  }

  private fun children(parent: Doc): Map<String, Doc?> {
    val listing =
      DocumentsContract.buildChildDocumentsUriUsingTree(
        parent.uri,
        DocumentsContract.getDocumentId(parent.uri),
      )
    return checkNotNull(resolver.query(listing, fields, null, null, null)) {
        "Cannot list the selected folder"
      }
      .use { cursor ->
        val result = mutableMapOf<String, Doc?>()
        while (cursor.moveToNext()) {
          checkStop()
          check(cursor.position < 50000) { "Destination folder has too many entries" }
          val name = cursor.getString(1)
          val normalized = key(name)
          result[normalized] =
            if (result.containsKey(normalized)) null
            else
              Doc(
                DocumentsContract.buildDocumentUriUsingTree(parent.uri, cursor.getString(0)),
                name,
                cursor.getString(2) == Document.MIME_TYPE_DIR,
              )
        }
        result
      }
  }

  private fun parent(root: Doc, path: String, create: Boolean, cached: Boolean): Doc? {
    var node = root
    for (component in path.split('/').dropLast(1)) {
      node =
        child(node, component, cached)
          ?: if (create) create(node, component, Document.MIME_TYPE_DIR) else return null
      if (!node.directory) throw Collision("A file occupies the destination folder $component")
    }
    return node
  }

  private fun create(parent: Doc, name: String, mime: String): Doc {
    val uri =
      checkNotNull(DocumentsContract.createDocument(resolver, parent.uri, mime, name)) {
        "Cannot create document in the selected folder"
      }
    directoryCache.remove(parent.uri)
    val result = doc(uri)
    if (result.name != name) {
      runCatching { DocumentsContract.deleteDocument(resolver, uri) }
      throw Collision("The Android folder provider changed the name $name")
    }
    return result
  }

  private fun rename(parent: Doc, file: Doc, name: String): Doc {
    if (child(parent, name, false) != null) throw Collision("Destination changed during sync")
    val uri =
      checkNotNull(DocumentsContract.renameDocument(resolver, file.uri, name)) {
        "Cannot rename the staged document"
      }
    directoryCache.remove(parent.uri)
    return doc(uri)
  }

  private fun baseline(target: Target, path: String): String? =
    db
      .rawQuery("SELECT digest FROM baseline WHERE scope=? AND path=?", arrayOf(target.scope, path))
      .use {
        if (it.moveToFirst()) it.getString(0) else null
      }

  private fun remember(target: Target, path: String, digest: String) {
    db.replaceOrThrow(
      "baseline",
      null,
      contentValuesOf("scope" to target.scope, "path" to path, "digest" to digest),
    )
  }

  private fun pending(target: Target): Pending? =
    db
      .rawQuery(
        "SELECT path,stage,backup,previous,incoming FROM pending WHERE scope=?",
        arrayOf(target.scope),
      )
      .use {
        if (it.moveToFirst())
          Pending(
            it.getString(0),
            it.getString(1),
            it.getString(2),
            it.getString(3),
            it.getString(4),
          )
        else null
      }

  private fun checkStop() {
    check(!Thread.currentThread().isInterrupted && (token == 0L || !Native.syncCancelled(token))) {
      "Folder sync cancelled"
    }
  }

  private fun hash(file: Doc): String {
    if (file.directory) throw Collision("A folder occupies the destination file " + file.name)
    val digest = MessageDigest.getInstance("SHA-256")
    val buffer = ByteArray(65536)
    var total = 0L
    checkNotNull(resolver.openInputStream(file.uri)) { "Cannot read the destination file" }
      .use {
        while (true) {
          checkStop()
          val count = it.read(buffer)
          if (count < 0) break
          total += count
          if (total > 4L * 1024 * 1024 * 1024) throw Collision("Destination file exceeds 4 GiB")
          digest.update(buffer, 0, count)
        }
      }
    return digest.digest().joinToString("") { "%02x".format(it) }
  }

  private fun copyVerified(privateFile: File, document: Doc, size: Long) {
    val pfd =
      checkNotNull(resolver.openFileDescriptor(document.uri, "w")) {
        "Cannot write the staged document"
      }
    ParcelFileDescriptor.AutoCloseOutputStream(pfd).use { output ->
      privateFile.inputStream().use { input ->
        val buffer = ByteArray(65536)
        var copied = 0L
        while (true) {
          checkStop()
          val count = input.read(buffer)
          if (count < 0) break
          copied += count
          check(copied <= size) { "Verified staging size changed" }
          output.write(buffer, 0, count)
        }
        check(copied == size) { "Verified staging size changed" }
      }
      output.fd.sync()
    }
  }

  private fun recover(target: Target): Boolean {
    val job = pending(target) ?: return false
    val directory =
      parent(root(target.tree), job.path, false, false)
        ?: error("Folder was moved during a pending sync")
    val name = job.path.substringAfterLast('/')
    val final = child(directory, name, false)
    var previous = child(directory, job.backup, false)
    val committed = final?.let(::hash) == job.incoming
    if (final == null && previous != null) {
      val restored = rename(directory, previous, name)
      check(restored.name == name) {
        "Could not restore " + job.path + "; previous version is at " + restored.name
      }
      previous = null
    }
    val stage = child(directory, job.stage, false)
    if (stage != null)
      check(!stage.directory && DocumentsContract.deleteDocument(resolver, stage.uri)) {
        "Cannot remove abandoned folder sync staging"
      }
    db.transaction {
      if (committed) remember(target, job.path, job.incoming)
      if (previous != null)
        db.replaceOrThrow(
          "backups",
          null,
          contentValuesOf(
            "scope" to target.scope,
            "path" to job.path,
            "name" to previous.name,
            "digest" to checkNotNull(job.previous),
          ),
        )
      db.delete("pending", "scope=?", arrayOf(target.scope))
    }
    return committed
  }

  @Synchronized
  fun recoverOnLaunch(): List<String> =
    targets().mapNotNull { selected ->
      runCatching { if (hasGrant(selected.tree)) recover(selected) }.exceptionOrNull()?.message
    }

  private fun begin(name: String, fingerprint: String, preview: Boolean) {
    val selected = target(name)
    check(selected != null && selected.peer == fingerprint) {
      "This paired device is not authorized for the requested folder"
    }
    requireGrant(selected)
    if (preview) check(pending(selected) == null) { "Run folder recovery before previewing" }
    else recover(selected)
    active = selected
    activeRoot = root(selected.tree)
    manifest = PathName("")
    manifestNodes = 0
    directoryCache.clear()
  }

  private fun validate(path: String) {
    var current = manifest
    for (name in path.split('/')) {
      val normalized = key(name)
      require(!normalized.startsWith(PREFIX)) { "Reserved folder sync path" }
      val entry =
        current.children.getOrPut(normalized) {
          check(++manifestNodes <= 100000) { "The source folder has too many path components" }
          PathName(name)
        }
      require(entry.spelling == name) { "Conflicting names in the source folder" }
      current = entry
    }
  }

  private fun inspect(path: String, digest: String, preview: Boolean, cached: Boolean): Int {
    return try {
      val parent = parent(activeRoot, path, false, cached)
      val current = parent?.let { child(it, path.substringAfterLast('/'), cached) }?.let(::hash)
      val action = folderSyncDecision(digest, current, baseline(active, path))
      if (action == 3 && !preview) remember(active, path, digest)
      if ((action == 1 || action == 2) && parent != null) {
        for (backup in backups(active, path)) {
          val copy = child(parent, backup.name, cached)
          if (copy != null && hash(copy) != backup.digest) return 4
        }
      }
      action
    } catch (_: Collision) {
      4
    }
  }

  private fun publish(
    path: String,
    digest: String,
    size: Long,
    expected: Int,
    file: File,
  ): Boolean {
    requireGrant(active)
    if (inspect(path, digest, true, false) != expected) return false
    val parent = checkNotNull(parent(activeRoot, path, true, false))
    val name = path.substringAfterLast('/')
    val prefix = PREFIX + UUID.randomUUID()
    val stageName = "$prefix-stage"
    val backupName = "$prefix-previous"
    val previousDigest = if (expected == 2) checkNotNull(baseline(active, path)) else null
    val older = backups(active, path)
    db.insertOrThrow(
      "pending",
      null,
      contentValuesOf(
        "scope" to active.scope,
        "path" to path,
        "stage" to stageName,
        "backup" to backupName,
        "previous" to previousDigest,
        "incoming" to digest,
      ),
    )
    try {
      val stage = create(parent, stageName, "application/octet-stream")
      copyVerified(file, stage, size)
      check(hash(stage) == digest) { "Android failed to verify the staged document" }
      checkStop()
      requireGrant(active)
      val current = child(parent, name, false)
      if (current?.let(::hash) != previousDigest)
        throw Collision("Destination was edited during sync")
      if (current != null) {
        val backup = rename(parent, current, backupName)
        check(backup.name == backupName) {
          "Provider renamed the previous version to " + backup.name
        }
        if (hash(backup) != previousDigest) throw Collision("Destination was edited during sync")
      }
      checkStop()
      val published = rename(parent, stage, name)
      if (published.name != name) {
        if (hash(published) == digest) DocumentsContract.deleteDocument(resolver, published.uri)
        throw Collision("The requested destination name became occupied")
      }
      if (!recover(active)) return false
      for (backup in older) {
        runCatching {
          val doc = child(parent, backup.name, false)
          if (
            doc == null ||
              (hash(doc) == backup.digest && DocumentsContract.deleteDocument(resolver, doc.uri))
          )
            db.delete("backups", "name=?", arrayOf(backup.name))
        }
      }
      return true
    } catch (failure: Exception) {
      val stopped = token
      token = 0
      try {
        recover(active)
      } catch (recovery: Exception) {
        failure.addSuppressed(recovery)
        throw failure
      } finally {
        token = stopped
      }
      directoryCache.clear()
      if (failure is Collision) return false
      throw failure
    }
  }

  // The native worker invokes this synchronously with UTF-8 arguments and owns the stop token.
  @Synchronized
  fun dispatch(operation: Int, arguments: Array<ByteArray>, stopToken: Long): ByteArray {
    token = stopToken
    val args = arguments.map { it.toString(Charsets.UTF_8) }
    return try {
      val result =
        when (operation) {
          0 -> {
            begin(args[0], args[1], args[2] == "1")
            ""
          }
          1 -> {
            validate(args[0])
            ""
          }
          2 -> inspect(args[0], args[1], args[3] == "1", true).toString()
          3 ->
            if (publish(args[0], args[1], args[2].toLong(), args[3].toInt(), File(args[4]))) "1"
            else "0"
          else -> error("Unknown folder storage operation")
        }
      result.toByteArray()
    } catch (failure: Exception) {
      ("!" + (failure.message ?: "Android folder storage failed").take(480)).toByteArray()
    } finally {
      token = 0
    }
  }

  @Synchronized override fun close() = store.close()
}
