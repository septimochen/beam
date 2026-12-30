package org.beam.android

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Intent
import android.content.pm.ServiceInfo
import android.net.Uri
import android.net.wifi.WifiManager
import android.os.Binder
import android.os.CancellationSignal
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.ParcelFileDescriptor
import androidx.core.content.edit
import java.io.File
import java.io.InputStream
import java.util.UUID
import java.util.concurrent.Executors
import java.util.concurrent.Future

internal fun humanSize(bytes: Double): String {
  val units = listOf("B", "KB", "MB", "GB", "TB", "PB", "EB")
  var value = bytes
  var unit = 0
  while (value >= 1000 && unit + 1 < units.size) {
    value /= 1000
    unit++
  }
  return String.format(
    java.util.Locale.ROOT,
    if (unit == 0) "%.0f %s" else "%.2f %s",
    value,
    units[unit],
  )
}

class TransferService : Service() {
  inner class LocalBinder : Binder() {
    val service: TransferService
      get() = this@TransferService
  }

  private val binder = LocalBinder()
  private val main = Handler(Looper.getMainLooper())
  private val executor = Executors.newSingleThreadExecutor()
  internal val folderSync by lazy { FolderSync(applicationContext) }
  private val downloads = Executors.newSingleThreadExecutor()
  private val saving = mutableSetOf<String>()
  private var receiveActive = false
  private var session: NativeSession? = null
  private var multicast: WifiManager.MulticastLock? = null
  internal var advertise = true
    private set

  private fun enableMulticast() {
    if (multicast != null) return
    // Some devices filter mDNS on Wi-Fi. Keep direct IP transfers available if the lock fails.
    multicast =
      runCatching {
        applicationContext
          .getSystemService(WifiManager::class.java)
          ?.createMulticastLock("Beam:mDNS")
          ?.apply { acquire() }
      }
        .getOrNull()
  }

  private fun releaseMulticast() {
    multicast?.let { if (it.isHeld) it.release() }
    multicast = null
  }

  private var preparation: Future<*>? = null
  private var cancellation: CancellationSignal? = null
  @Volatile private var input: InputStream? = null
  private var generation = 0
  private var foreground = false
  private var lastNotification = 0L
  private var staged: File? = null
  private var destroyed = false
  internal var listener: (() -> Unit)? = null
  internal var receiveOnLaunchPending = true
  internal var status = "Choose content and a paired device"
    private set

  internal var sending = false
    private set

  internal var receiving = false
    private set

  internal var checking = false
    private set

  internal var port = 4269
    private set

  internal var timeoutSeconds = 30
    private set

  internal var receiveFolder = "received"
    private set

  internal var receivedText: String? = null
    private set

  internal var sendPercent = 0
    private set

  internal var receivePercent = 0
    private set

  internal var sendStatus = "Send: idle"
    private set

  internal var receiveStatus = "Receive: idle"
    private set

  internal var receivedFileStatus = ""
    private set

  internal var hasUnsavedFiles = false
    private set

  internal var receiveFailed = false
    private set

  internal val receivingContent: Boolean
    get() = receiveActive || saving.isNotEmpty()

  private var fileResultExpiresAt = 0L

  internal var connectivityStatus = ""
    private set

  internal val inbox: File
    get() = File(filesDir, receiveFolder)

  override fun onCreate() {
    super.onCreate()
    getSystemService(NotificationManager::class.java)
      .createNotificationChannel(
        NotificationChannel("transfers", "Beam transfers", NotificationManager.IMPORTANCE_LOW)
      )
    getSystemService(NotificationManager::class.java)
      .createNotificationChannel(
        NotificationChannel(
          "received",
          "Received files and text",
          NotificationManager.IMPORTANCE_DEFAULT,
        )
      )
    try {
      // Canonicalize /data/user/0 aliases before the core checks each ancestor.
      val settings = getSharedPreferences("settings", MODE_PRIVATE)
      port = settings.getInt("port", 4269)
      timeoutSeconds = settings.getInt("timeout", 30)
      advertise = settings.getBoolean("advertise", true)
      receiveFolder = settings.getString("folder", "received") ?: "received"
      // Older releases persisted a completion banner as a setting.
      settings.edit { remove("lastReceivedFile") }
      validateSettings(receiveFolder, port, timeoutSeconds)
      val syncStaging = File(filesDir, "sync-incoming")
      check(syncStaging.deleteRecursively() && syncStaging.mkdirs()) {
        "Cannot prepare folder sync staging"
      }
      session =
        NativeSession(
          File(filesDir.canonicalFile, "identity").path,
          port,
          timeoutSeconds * 1000,
          folderSync,
          advertise,
        )
      executor.execute {
        val errors = runCatching {
          folderSync.recoverOnLaunch()
        }
          .getOrElse {
            listOf(it.message ?: "Folder sync recovery failed")
          }
        if (errors.isNotEmpty()) main.post { if (!destroyed) report(errors.first()) }
      }
      inbox.mkdirs()
      hasUnsavedFiles = pendingDownloads().isNotEmpty()
      File(filesDir, "outbox").apply {
        deleteRecursively()
        mkdirs()
      }
    } catch (error: Exception) {
      status = error.message ?: "Beam initialization failed"
    }
    main.post(poll)
  }

  internal fun call(command: Int, vararg arguments: String): List<String> {
    if (
      (command == Command.RECEIVE && advertise) ||
        command == Command.CHECK ||
        command == Command.SEND
    )
      enableMulticast()
    return checkNotNull(session) { status }.call(command, *arguments)
  }

  internal fun editSync(action: FolderSync.() -> String) {
    executor.execute {
      val message = runCatching {
        folderSync.action()
      }
        .getOrElse {
          it.message ?: "Folder sync settings failed"
        }
      main.post { if (!destroyed) report(message) }
    }
  }

  internal fun report(message: String) {
    status = message
    listener?.invoke()
  }

  private fun openApp(): PendingIntent =
    PendingIntent.getActivity(
      this,
      0,
      Intent(this, MainActivity::class.java),
      PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
    )

  private fun receivedNotification(success: Boolean, text: Boolean = false) {
    try {
      getSystemService(NotificationManager::class.java)
        .notify(
          2,
          Notification.Builder(this, "received")
            .setSmallIcon(R.drawable.ic_beam_monochrome)
            .setContentTitle(
              if (success) if (text) "Text received" else "File received" else "File needs saving"
            )
            .setContentText(
              if (success) if (text) "Open Beam to view received text" else "Saved to Downloads"
              else "Open Beam to retry saving to Downloads"
            )
            .setContentIntent(openApp())
            .setAutoCancel(true)
            .setVisibility(Notification.VISIBILITY_PRIVATE)
            .build(),
        )
    } catch (_: SecurityException) {
      // Notification permission is optional; the in-app result remains visible.
    }
  }

  private fun notification(): Notification {
    val stop =
      PendingIntent.getService(
        this,
        1,
        Intent(this, TransferService::class.java).setAction("stop"),
        PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
      )
    val builder =
      Notification.Builder(this, "transfers")
        .setSmallIcon(R.drawable.ic_beam_monochrome)
        .setContentTitle("Beam")
        .setContentText(
          when {
            saving.isNotEmpty() -> "Saving verified file to Downloads…"
            receiveActive -> receiveStatus
            sending -> sendStatus
            receiving -> "Ready to receive · files save to Downloads"
            else -> "Checking peer connectivity"
          }
        )
        .setContentIntent(openApp())
        .setOngoing(true)
        .setOnlyAlertOnce(true)
        .addAction(Notification.Action.Builder(null, "Stop", stop).build())
    if (saving.isNotEmpty()) builder.setProgress(0, 0, true)
    else if (receiveActive || sending)
      builder.setProgress(100, if (receiveActive) receivePercent else sendPercent, false)
    return builder.build()
  }

  private fun beginForeground() {
    startForegroundService(Intent(this, TransferService::class.java))
    startForeground(1, notification(), ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE)
    foreground = true
  }

  override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
    if (intent?.action == "stop") {
      cancelSend()
      stopReceiving()
    }
    return START_NOT_STICKY
  }

  internal fun send(peer: String, kind: String, uri: Uri?, name: String, content: String) {
    check(!sending) { "A send is already running" }
    require(peer.isNotEmpty()) { "Choose a paired device" }
    if (kind != "file") {
      beginForeground()
      try {
        call(Command.SEND, peer, kind, "", Selection.text(content))
        sending = true
      } catch (error: Exception) {
        finishIdle()
        throw error
      }
      return
    }
    requireNotNull(uri) { "Choose a file first" }
    Selection.contentUri(uri.scheme, uri.authority)
    Selection.filename(name)
    beginForeground()
    sending = true
    status = "Preparing selected file…"
    val ticket = ++generation
    val signal = CancellationSignal()
    cancellation = signal
    preparation = executor.submit {
      val directory = File(File(filesDir, "outbox"), UUID.randomUUID().toString())
      try {
        check(directory.mkdirs()) { "Cannot create private staging directory" }
        val file = File(directory, name)
        val descriptor =
          contentResolver.openFileDescriptor(uri, "r", signal) ?: error("Cannot read selected file")
        ParcelFileDescriptor.AutoCloseInputStream(descriptor).use { source ->
          input = source
          file.outputStream().use { output ->
            Selection.copy(source, output, Selection.MAX_FILE) { signal.isCanceled }
          }
        }
        main.post {
          if (destroyed || ticket != generation) directory.deleteRecursively()
          else {
            preparation = null
            cancellation = null
            staged = directory
            try {
              call(Command.SEND, peer, "file", file.canonicalPath, "")
            } catch (error: Exception) {
              sending = false
              status = error.message ?: "Send failed"
              cleanupStaged()
            }
          }
        }
      } catch (error: Exception) {
        directory.deleteRecursively()
        main.post {
          if (!destroyed && ticket == generation) {
            preparation = null
            cancellation = null
            sending = false
            status = error.message ?: "Cannot prepare file"
          }
        }
      } finally {
        input = null
      }
    }
  }

  internal fun startReceiving() {
    check(!receiving) { "Receiver is already running" }
    receiveOnLaunchPending = false
    receiveFailed = false
    beginForeground()
    try {
      call(Command.RECEIVE, inbox.canonicalPath)
      receiving = true
      getSystemService(NotificationManager::class.java).notify(1, notification())
      status = "Starting receiver…"
      receiveStatus = status
    } catch (error: Exception) {
      finishIdle()
      throw error
    }
  }

  internal fun checkConnectivity(peer: String) {
    check(!checking) { "A connectivity check is already running" }
    beginForeground()
    try {
      call(Command.CHECK, peer)
      checking = true
      connectivityStatus = "Checking $peer…"
    } catch (error: Exception) {
      finishIdle()
      throw error
    }
  }

  private fun validateSettings(folder: String, port: Int, timeout: Int) {
    Selection.filename(folder)
    require(folder !in listOf("identity", "outbox", "sync-incoming")) {
      "Choose a separate receive folder"
    }
    require(port in 1..65535 && timeout in 1..86400) { "Invalid port or timeout" }
  }

  @android.annotation.SuppressLint("UseKtx") // Preserve the checked synchronous commit result.
  internal fun saveSettings(
    folder: String,
    port: Int,
    timeout: Int,
    alias: String? = null,
    advertise: Boolean = this.advertise,
  ) {
    check(!sending && !receiving && !checking && saving.isEmpty()) {
      "Stop transfers and connectivity checks before editing settings"
    }
    validateSettings(folder, port, timeout)
    check(folder == receiveFolder || pendingDownloads().isEmpty()) {
      "Retry saving pending files to Downloads before changing the receive folder."
    }
    val destination = File(filesDir, folder)
    check(destination.isDirectory || destination.mkdir()) { "Cannot create receive folder" }
    val replacement =
      NativeSession(
        File(filesDir.canonicalFile, "identity").path,
        port,
        timeout * 1000,
        folderSync,
        advertise,
      )
    val previous = call(Command.HOSTNAMES)[1]
    try {
      if (alias != null && alias != previous) replacement.call(Command.SET_HOSTNAME_ALIAS, alias)
    } catch (error: Exception) {
      replacement.close()
      throw error
    }
    if (
      !getSharedPreferences("settings", MODE_PRIVATE)
        .edit()
        .putString("folder", folder)
        .putInt("port", port)
        .putInt("timeout", timeout)
        .putBoolean("advertise", advertise)
        .commit()
    ) {
      replacement.close()
      if (alias != null && alias != previous) call(Command.SET_HOSTNAME_ALIAS, previous)
      error("Cannot save settings")
    }
    session?.close()
    session = replacement
    receiveFolder = folder
    this.advertise = advertise
    this.port = port
    timeoutSeconds = timeout
    report("Settings saved. Start receiving to apply them now.")
  }

  internal fun cancelSend() {
    ++generation
    cancellation?.cancel()
    try {
      input?.close()
    } catch (_: Exception) {
      /* Cancellation also closes the provider FD. */
    }
    preparation?.cancel(true)
    preparation = null
    cancellation = null
    session?.call(Command.CANCEL)
    // The native worker retains ownership until it reports idle.
    status = "Cancelling send…"
  }

  internal fun stopReceiving() {
    receiveOnLaunchPending = false
    session?.call(Command.STOP)
    status = "Stopping receiver…"
  }

  internal fun unpair(peer: String) {
    require(call(Command.PEERS).chunked(3).any { it[0] == peer }) { "Device is no longer paired" }
    mutateDevices(Command.UNPAIR, peer)
    report("Unpaired $peer on this device. Pair again to reconnect.")
  }

  internal fun mutateDevices(command: Int, vararg arguments: String): List<String> {
    require(
      command in listOf(Command.EDIT_DEVICE, Command.IMPORT_DEVICES, Command.PAIR, Command.UNPAIR)
    )
    val resume = receiving || receiveOnLaunchPending
    cancelSend()
    try {
      return call(command, *arguments)
    } finally {
      val busy = call(Command.BUSY)
      sending = busy[0] == "1"
      receiving = busy[1] == "1"
      checking = busy[2] == "1"
      if (!sending) cleanupStaged()
      receiveOnLaunchPending = resume
      connectivityStatus = ""
      finishIdle()
    }
  }

  private fun cleanupStaged() {
    staged?.deleteRecursively()
    staged = null
  }

  private fun pendingDownloads() =
    inbox.listFiles()?.filter { it.isFile && !it.name.startsWith('.') } ?: emptyList()

  internal fun retrySavingReceivedFiles() {
    val files = pendingDownloads()
    if (files.isEmpty()) return
    if (!foreground) beginForeground()
    files.forEach { saveReceivedFile(it.name) }
    listener?.invoke()
  }

  internal fun clearReceiveResult() {
    if (fileResultExpiresAt == 0L) return
    val previousFileStatus = receivedFileStatus
    fileResultExpiresAt = 0L
    receivedFileStatus = ""
    if (!receivingContent) {
      val previousReceiveStatus = receiveStatus
      receiveStatus =
        if (receiving) "Receiving from paired devices on port $port" else "Receive: idle"
      receivePercent = 0
      if (status == previousFileStatus || status == previousReceiveStatus) status = receiveStatus
    }
    listener?.invoke()
  }

  private fun saveReceivedFile(name: String) {
    Selection.filename(name)
    if (!saving.add(name)) return
    fileResultExpiresAt = 0L
    val source = File(inbox, name)
    receivedFileStatus = "Saving $name to Downloads…"
    downloads.submit {
      var message: String
      var success = false
      try {
        val saved =
          ReceivedDownloads(contentResolver).save(source) { percent ->
            main.post {
              if (!destroyed) {
                receivedFileStatus = "Saving $name to Downloads: $percent%"
                listener?.invoke()
              }
            }
          }
        success = true
        message = "Saved ${saved.name} to Downloads"
        if (!source.delete()) message += " · Temporary copy could not be removed"
      } catch (error: Exception) {
        message = "Could not save $name to Downloads: ${error.message}. Tap Retry saving."
      }
      main.post {
        saving.remove(name)
        if (!destroyed) {
          receivedFileStatus = message
          hasUnsavedFiles = pendingDownloads().isNotEmpty()
          fileResultExpiresAt = if (success) android.os.SystemClock.elapsedRealtime() + 8000 else 0L
          status = message
          receivedNotification(success)
          listener?.invoke()
          finishIdle()
        }
      }
    }
  }

  private fun finishIdle() {
    if (!sending && !(receiving && advertise) && !checking) releaseMulticast()
    if (!sending && !receiving && !checking && saving.isEmpty() && foreground) {
      stopForeground(STOP_FOREGROUND_REMOVE)
      foreground = false
      stopSelf()
    }
  }

  private val poll =
    object : Runnable {
      override fun run() {
        try {
          session?.let { native ->
            native.call(Command.EVENTS).chunked(11).forEach { event ->
              if (event[0] == "2") {
                connectivityStatus = event[2]
                return@forEach
              }
              status =
                when (event[1]) {
                  "0" -> {
                    // Listening restarts after each transfer. Keep its result visible.
                    if (receiveStatus == "Starting receiver…")
                      receiveStatus = "Receiving from paired devices on port $port"
                    receiveStatus
                  }
                  "1" -> {
                    if (event[0] == "1") {
                      clearReceiveResult()
                      receiveFailed = false
                    }
                    val stages =
                      listOf(
                        "Hashing",
                        "Connecting",
                        "Waiting",
                        "Transferring",
                        "Verifying",
                        "Complete",
                      )
                    val percent =
                      if (event[7].toLong() == 0L) 0
                      else (100.0 * event[6].toDouble() / event[7].toDouble()).toInt()
                    if (event[0] == "0") sendPercent = percent
                    else {
                      receivePercent = percent
                      receiveActive = event[5] != "5"
                    }
                    "${if (event[0] == "1") "Receive · " else ""}${stages[event[5].toInt()]}: $percent% · " +
                      "${humanSize(event[6].toDouble())} / ${humanSize(event[7].toDouble())} · ${humanSize(event[8].toDouble())}/s"
                  }
                  "2" ->
                    if (event[9] == "folder") event[10].lineSequence().first()
                    else
                      "Verified ${if (event[0] == "0") "sent" else "received"}: ${event[3]} (${humanSize(event[4].toDouble())})"
                  "3",
                  "4" -> event[2]
                  "5" -> if (status == "Stopping receiver…") "Receiver stopped" else status
                  else -> status
                }
              if (event[1] == "2") {
                if (event[0] == "0") sendPercent = 100 else receivePercent = 100
                if (event[0] == "1") {
                  receiveActive = false
                  if (event[9] == "2") {
                    receivedText = event[10]
                    receivedNotification(true, text = true)
                  } else if (event[9] != "folder") saveReceivedFile(event[3])
                }
              }
              if (event[0] == "1" && event[1] in listOf("3", "4", "5")) {
                receiveActive = false
                receiveFailed = event[1] == "3"
              }
              if (event[0] == "0") sendStatus = status else receiveStatus = status
            }
            val wasReceiving = receiving
            val busy = native.call(Command.BUSY)
            sending = preparation != null || busy[0] == "1"
            receiving = busy[1] == "1"
            checking = busy[2] == "1"
            val now = android.os.SystemClock.elapsedRealtime()
            if (
              foreground &&
                (sending || receiving || checking) &&
                (receiving != wasReceiving || now - lastNotification >= 250)
            ) {
              getSystemService(NotificationManager::class.java).notify(1, notification())
              lastNotification = now
            }
            if (!sending) cleanupStaged()
          }
          finishIdle()
          if (
            fileResultExpiresAt != 0L &&
              android.os.SystemClock.elapsedRealtime() >= fileResultExpiresAt
          )
            clearReceiveResult()
          listener?.invoke()
        } catch (error: Exception) {
          status = error.message ?: "Beam operation failed"
        }
        main.postDelayed(this, 100)
      }
    }

  override fun onBind(intent: Intent?): IBinder = binder

  override fun onDestroy() {
    destroyed = true
    listener = null
    main.removeCallbacksAndMessages(null)
    cancelSend()
    executor.shutdownNow()
    session?.close() // Cancels and joins both native workers before deleting their mailbox.
    session = null
    releaseMulticast()
    folderSync.close()
    downloads.shutdownNow()
    cleanupStaged()
    super.onDestroy()
  }
}
