package dev.nfs3ps1.port

import android.content.ActivityNotFoundException
import android.content.ClipData
import android.content.Context
import android.content.Intent
import android.hardware.input.InputManager
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.provider.Settings
import android.util.Log
import android.view.KeyEvent
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.ActivityResultLauncher
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.core.content.FileProvider
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.io.InputStream
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/** What the application opens with: Play and the settings. The game is another activity, in a process of its own. */
class LauncherActivity : ComponentActivity() {
    /** Asked before something is done that cannot be taken back. */
    internal class Question(val text: String, val yes: String, val title: String? = null, val action: () -> Unit)

    /** A memory card: `used` of its blocks, -1 if the file is no card; null in `cards` if there is no file. */
    internal class Card(val used: Int)

    /** An image in the game's folder. `title` is what the player calls it, "" if nothing; `key` tells when it has to be looked at anew. */
    internal class Image(val name: String, val title: String, val size: Long, val playing: Boolean, val key: String) {
        /** Null till it is known. */
        val check get() = known[key]
    }

    internal val touches by lazy { Device.touches(this) }

    /** What the phone's screen can do, in Hz. Some do more with fewer pixels, but the game leaves those as they are (GameActivity.askForRefresh). */
    @Suppress("DEPRECATION")            // the newer way asks for Android 11
    internal fun fastestRefresh(): Int = windowManager.defaultDisplay.run {
        supportedModes.filter { it.physicalWidth == mode.physicalWidth && it.physicalHeight == mode.physicalHeight }.maxOfOrNull { Math.round(it.refreshRate) } ?: Math.round(refreshRate)
    }

    /** Looked for each time the launcher comes to the front: an image may be put into the folder from outside. */
    internal var image by mutableStateOf<GameImage?>(null)
        private set
    /** All the images there are. */
    internal var images by mutableStateOf<List<Image>>(emptyList())
        private set
    /** What the image to play is; null till that is known. */
    internal val check get() = images.firstOrNull { it.playing }?.check
    /** The image a new name is asked for. */
    internal var renaming by mutableStateOf<Image?>(null)
    internal var cards by mutableStateOf<List<Card?>>(listOf(null, null))
        private set
    /** A card is being read or written. */
    internal var cardBusy by mutableStateOf(false)
        private set
    /** How the last import or export of a card went. */
    internal var cardNotice by mutableStateOf<String?>(null)
    /** The logs are being packed. */
    internal var logsBusy by mutableStateOf(false)
        private set
    /** How the last export of the logs went. */
    internal var logsNotice by mutableStateOf<String?>(null)
    internal var question by mutableStateOf<Question?>(null)
    /** A newer version that the player has not skipped. */
    internal var update by mutableStateOf<AppUpdater.Release?>(null)
        private set
    /** How far its download is, 0 to 100; -1: none. */
    internal var updatePercent by mutableIntStateOf(-1)
        private set
    /** What came of a check the player asked for. */
    internal var updateNotice by mutableStateOf<String?>(null)
    /** The player whose gamepad is waited for, 0 or 1; -1: none. */
    internal var capturingSlot by mutableIntStateOf(-1)
    /** Goes up when a gamepad comes or goes. */
    internal var padsChanged by mutableIntStateOf(0)
        private set
    /** Goes up when the launcher comes to the front: the settings may be others then. */
    internal var returned by mutableIntStateOf(0)
        private set

    private val handler = Handler(Looper.getMainLooper())
    private var starting = false
    private var swallowKeyUp = KeyEvent.KEYCODE_UNKNOWN
    private var cardAsked = 0

    /* The one download or install that runs. */
    private var updateWorker: Thread? = null
    private var updateChecks = false
    /* The player waits for what the check that runs finds. */
    private var updateAsked = false
    /* The APK that waits while the player is in Android's settings to allow the install, or anywhere else but here. Kept over a new start of the
     * launcher: Android 11 ends an application when it gives that leave. */
    private var updateWaiting: File? = null
    @Volatile private var inFront = false

    private val pickImage = registerForActivityResult(ActivityResultContracts.OpenDocument()) { it?.let(::bringImage) }
    /* A TV's own window for this is often an empty one; there a file manager that is installed answers this other question. */
    private val pickImageElsewhere = registerForActivityResult(ActivityResultContracts.GetContent()) { it?.let(::bringImage) }
    private val pickCardElsewhere = registerForActivityResult(ActivityResultContracts.GetContent()) { it?.let(::bringCard) }
    private val pickCard = registerForActivityResult(ActivityResultContracts.OpenDocument()) { it?.let(::bringCard) }
    private val placeForCard = registerForActivityResult(ActivityResultContracts.CreateDocument("application/octet-stream")) { it?.let(::copyCardTo) }
    private val placeForLogs = registerForActivityResult(ActivityResultContracts.CreateDocument("application/zip")) { it?.let(::copyLogsTo) }

    private val pads = object : InputManager.InputDeviceListener {
        override fun onInputDeviceAdded(id: Int) { padsChanged++ }
        override fun onInputDeviceRemoved(id: Int) { padsChanged++ }
        override fun onInputDeviceChanged(id: Int) { padsChanged++ }
    }

    override fun attachBaseContext(context: Context) = super.attachBaseContext(Language.wrap(context))

    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        // The icon, for a task that something else has begun ("Open with", the installer): Android then puts a new launcher over the game.
        if (intent?.action == Intent.ACTION_MAIN && covering) return finish()
        cardAsked = savedInstanceState?.getInt(CARD_ASKED) ?: 0
        updateWaiting = savedInstanceState?.getString(UPDATE_WAITING)?.let(::File)?.takeIf { it.isFile }
        hideStatusBar()
        GamePreferences.begin(this)
        ImageImport.tidy(this)
        (getSystemService(INPUT_SERVICE) as InputManager).registerInputDeviceListener(pads, null)
        // "Open with" in a file manager; a start from the recent applications has the same intent once more
        if (savedInstanceState == null && intent?.action == Intent.ACTION_VIEW && intent.flags and Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY == 0)
            intent.data?.takeIf { it.scheme == "content" }?.let { withoutGame { bringImage(it) } }
        setContent { GameTheme { LauncherScreens(this) } }
        if (savedInstanceState == null) AppUpdater.clearDownloads(this)
        offer(AppUpdater.known(this))
        if (AppUpdater.checkDue(this)) checkForUpdate(false)
    }

    override fun onSaveInstanceState(state: Bundle) {
        super.onSaveInstanceState(state)
        state.putInt(CARD_ASKED, cardAsked)
        updateWaiting?.let { state.putString(UPDATE_WAITING, it.path) }
    }

    override fun onDestroy() {
        (getSystemService(INPUT_SERVICE) as InputManager).unregisterInputDeviceListener(pads)
        cancelUpdate()
        super.onDestroy()
    }

    override fun onResume() {
        super.onResume()
        GamePreferences.get(this)       // the game may have changed them
        returned++
        starting = false
        lookAround()
        inFront = true
        installWaiting()
    }

    override fun onPause() {
        inFront = false
        capturingSlot = -1
        handler.removeCallbacksAndMessages(null)
        super.onPause()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) hideStatusBar()
    }

    private fun hideStatusBar() {
        WindowCompat.getInsetsController(window, window.decorView).hide(WindowInsetsCompat.Type.statusBars())
    }

    fun versionLabel(): String = packageManager.getPackageInfo(packageName, 0).versionName ?: ""

    // ---- what there is in the game's folder ----

    internal fun lookAround() {
        val now = GameImage.find(this)
        image = now
        cards = List(2) { slot ->
            cardFile(slot).takeIf { it.isFile }?.let { file ->
                val card = if (file.length() > MemoryCard.MOST) null else MemoryCard.read(file.readBytes())
                Card(card?.let(MemoryCard::used) ?: -1)
            }
        }
        val language = Language.current(this)
        val preferences = GamePreferences.get(this)
        images = now.names.map { name ->
            val file = File(now.folder, name)
            Image(name, preferences.getString(GamePreferences.IMAGE_TITLE + name, "") ?: "", file.length(), name == now.file?.name,
                "${file.path} ${file.length()} ${file.lastModified()} $language")
        }
        // the one that is played comes first: Play waits for no other
        val unknown = images.sortedByDescending { it.playing }.filter { it.key !in known && asked.add(it.key) }
        if (unknown.isEmpty()) return
        val texts = Texts.of(this)
        Thread({
            for (one in unknown) {
                val answer = GameImage.check(File(now.folder, one.name), texts)
                runOnUiThread {
                    known[one.key] = answer
                    asked -= one.key
                }
            }
        }, "image check").start()
    }

    /* The game that runs has its image open. */
    private fun withoutGame(action: () -> Unit) {
        if (GameProcess.running(this)) question = Question(getString(R.string.game_first), getString(android.R.string.ok)) {}
        else action()
    }

    internal fun chooseImage(name: String) = withoutGame {
        GamePreferences.get(this).edit().putString(GamePreferences.IMAGE, name).commit()
        ImageImport.forget()
        lookAround()
    }

    internal fun renameImage(name: String, title: String) {
        val edit = GamePreferences.get(this).edit()
        if (title.isBlank()) edit.remove(GamePreferences.IMAGE_TITLE + name)
        else edit.putString(GamePreferences.IMAGE_TITLE + name, title.trim())
        edit.commit()
        lookAround()
    }

    /** `shown` is how the list calls it. */
    internal fun deleteImage(name: String, shown: String) = withoutGame {
        question = Question(getString(R.string.image_delete, shown, name), getString(R.string.delete)) {
            if (File(getExternalFilesDir(null), name).delete()) renameImage(name, "")
            else question = Question(getString(R.string.image_not_deleted, name), getString(android.R.string.ok)) {}
        }
    }

    // ---- the game ----

    /* Whether this launcher lies in its own task over the game or over another launcher, and not in a file manager's. */
    private val covering get() = !isTaskRoot && intent.flags and Intent.FLAG_ACTIVITY_NEW_TASK != 0

    fun startGame() {
        if (starting) return
        starting = true
        ImageImport.forget()
        startWhenGone(SystemClock.uptimeMillis() + GONE_WITHIN_MS)
    }

    /* Right after the game was left its process may still be ending. A game started into it would end with it. If it does not end, the game was not
     * left but waits in the background, and a second one would take its race down with it. */
    private fun startWhenGone(until: Long) {
        if (!GameProcess.running(this)) {
            startActivity(Intent(this, GameActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP))
        } else if (SystemClock.uptimeMillis() < until) {
            handler.postDelayed({ startWhenGone(until) }, 50)
        } else {
            starting = false
            if (covering) finish() else withoutGame(::startGame)
        }
    }

    fun editTouch(menu: Boolean) =
        startActivity(Intent(this, TouchEditorActivity::class.java).putExtra(TouchEditorActivity.MENU, menu))

    // ---- the image ----

    internal fun askForImage() = withoutGame { pick(pickImage, pickImageElsewhere) }

    /* The system's window for files, and if there is none any other program's. */
    private fun pick(own: ActivityResultLauncher<Array<String>>, elsewhere: ActivityResultLauncher<String>) {
        val ways = listOf({ own.launch(arrayOf("*/*")) }, { elsewhere.launch("*/*") })
        for (way in if (Device.television(this)) ways.reversed() else ways) {
            try {
                return way()
            } catch (e: ActivityNotFoundException) {
                continue
            }
        }
        question = Question(getString(R.string.no_picker, getExternalFilesDir(null)?.path ?: ""), getString(android.R.string.ok)) {}
    }

    private fun bringImage(picked: Uri) = ImageImport.start(this, picked)

    // ---- the memory cards ----

    private fun cardFile(slot: Int) = File(getExternalFilesDir(null), "card${slot + 1}.mcr")

    internal fun askForCard(slot: Int) {
        cardNotice = null
        cardAsked = slot
        // the game that runs has the card in its memory and would write over it
        if (GameProcess.running(this)) cardNotice = getString(R.string.game_first)
        else pick(pickCard, pickCardElsewhere)
    }

    internal fun exportCard(slot: Int) {
        cardNotice = null
        cardAsked = slot
        try {
            placeForCard.launch("nfs3-ps1-card${slot + 1}.mcr")
        } catch (e: ActivityNotFoundException) {
            cardNotice = getString(R.string.card_place, cardFile(slot).path)
        }
    }

    /* `work` on a thread of its own: the file may lie in a cloud, and its provider takes the time it likes. `then` gets what came of it. */
    private fun <T> withCard(work: () -> T, then: (T) -> Unit) {
        cardBusy = true
        Thread({
            val got = work()
            runOnUiThread {
                cardBusy = false
                then(got)
            }
        }, "card").start()
    }

    private fun bringCard(picked: Uri) {
        val slot = cardAsked
        withCard({
            try {
                contentResolver.openInputStream(picked)?.use { MemoryCard.read(atMost(it, MemoryCard.MOST)) }
            } catch (e: Exception) {          // a provider throws what it likes
                null
            }
        }) { card ->
            when {
                card == null -> cardNotice = getString(R.string.card_wrong)
                GameProcess.running(this) -> cardNotice = getString(R.string.game_first)        // started meanwhile
                else -> takeCard(slot, card)
            }
        }
    }

    private fun takeCard(slot: Int, card: ByteArray) {
        val write = {
            cardNotice = try {
                val part = File(cardFile(slot).path + ".part")
                FileOutputStream(part).use {
                    it.write(card)
                    it.fd.sync()
                }
                if (!part.renameTo(cardFile(slot))) throw IOException(part.name)
                getString(R.string.card_imported, slot + 1, MemoryCard.used(card))
            } catch (e: IOException) {
                getString(R.string.went_wrong, e.message)
            }
            lookAround()
        }
        if (cardFile(slot).exists()) question = Question(getString(R.string.card_replace, slot + 1), getString(R.string.replace), action = write)
        else write()
    }

    private fun copyCardTo(place: Uri) {
        val slot = cardAsked
        withCard({
            try {
                val card = cardFile(slot).readBytes()
                (contentResolver.openOutputStream(place, "wt") ?: throw IOException()).use { it.write(card) }
                getString(R.string.card_exported, slot + 1)
            } catch (e: Exception) {
                getString(R.string.went_wrong, e.message ?: "")
            }
        }) { cardNotice = it }
    }

    /* One byte more than that is enough to see that the file is no card. */
    private fun atMost(from: InputStream, count: Int): ByteArray {
        val all = ByteArrayOutputStream()
        val buffer = ByteArray(16384)
        while (all.size() <= count) {
            val got = from.read(buffer)
            if (got < 0) return all.toByteArray()
            all.write(buffer, 0, got)
        }
        return ByteArray(0)
    }

    // ---- the logs ----

    private fun logsName() = "nfs3-ps1-logs-" + SimpleDateFormat("yyyyMMdd-HHmm", Locale.ROOT).format(Date()) + ".zip"

    /* `work` packs them, on a thread of its own, and tells what is to be said. */
    private fun packLogs(work: () -> String) {
        if (logsBusy) return
        logsBusy = true
        logsNotice = null
        Thread({
            val said = try {
                work()
            } catch (e: Exception) {          // a provider throws what it likes
                getString(R.string.went_wrong, e.message ?: "")
            }
            runOnUiThread {
                logsBusy = false
                logsNotice = said
            }
        }, "logs").start()
    }

    internal fun exportLogs() {
        logsNotice = null
        try {
            placeForLogs.launch(logsName())
        } catch (e: ActivityNotFoundException) {
            logsNotice = getString(R.string.logs_place, getExternalFilesDir(null)?.path ?: "")
        }
    }

    private fun copyLogsTo(place: Uri) = packLogs {
        (contentResolver.openOutputStream(place, "wt") ?: throw IOException()).use { LogBundle.write(applicationContext, it) }
        getString(R.string.logs_exported)
    }

    /** The zip goes to another application: any that takes it or, for the developer, one for mail. The player sends it there. */
    internal fun sendLogs(toDeveloper: Boolean) = packLogs {
        val folder = File(cacheDir, "logs")
        folder.listFiles()?.forEach { it.delete() }
        folder.mkdirs()
        val zip = File(folder, logsName())
        FileOutputStream(zip).use { LogBundle.write(applicationContext, it) }
        val uri = FileProvider.getUriForFile(this, "$packageName.logs", zip)
        val send = Intent(Intent.ACTION_SEND).setType(if (toDeveloper) "message/rfc822" else "application/zip")
            .putExtra(Intent.EXTRA_STREAM, uri)
            .putExtra(Intent.EXTRA_SUBJECT, zip.name)
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        send.clipData = ClipData.newRawUri(zip.name, uri)       // the window where the application is chosen may read it too
        if (toDeveloper)
            send.putExtra(Intent.EXTRA_EMAIL, arrayOf(getString(R.string.developer_email))).putExtra(Intent.EXTRA_TEXT, getString(R.string.logs_mail))
        runOnUiThread {
            try {
                startActivity(Intent.createChooser(send, getString(R.string.logs_share)))
            } catch (e: ActivityNotFoundException) {
                logsNotice = getString(R.string.went_wrong, e.message ?: "")
            }
        }
        getString(R.string.logs_packed)
    }

    internal fun clearLogs() = withoutGame {
        question = Question(getString(R.string.logs_clear_question), getString(R.string.logs_clear)) {
            packLogs {
                LogBundle.clear(applicationContext)
                getString(R.string.logs_cleared)
            }
        }
    }

    // ---- updates ----

    /** Asks GitHub for a newer version. `asked` by the player: what it found is said, and a version skipped before is offered again. That goes for
     *  a check too that is already under way: without a network it can hang for long. */
    internal fun checkForUpdate(asked: Boolean) {
        if (asked) {
            updateAsked = true
            updateNotice = getString(R.string.update_checking)
        }
        if (updateChecks) return
        updateChecks = true
        Thread({
            var release: AppUpdater.Release? = null
            var failure: Exception? = null
            try {
                release = AppUpdater.check(applicationContext)
            } catch (e: Exception) {
                Log.w("LauncherActivity", "The check for updates failed", e)
                failure = e
            }
            runOnUiThread {
                updateChecks = false
                val said = updateAsked
                updateAsked = false
                if (said) updateNotice = when {
                    failure != null -> getString(R.string.update_check_failed, reason(failure))
                    release == null -> getString(R.string.update_none)
                    else -> null            // it is offered right there
                }
                if (failure != null) return@runOnUiThread
                if (said) GamePreferences.get(this).edit().remove(GamePreferences.UPDATE_SKIPPED).commit()
                offer(release)
            }
        }, "update check").start()
    }

    private fun offer(release: AppUpdater.Release?) {
        val skipped = GamePreferences.get(this).getString(GamePreferences.UPDATE_SKIPPED, "")
        update = release?.takeIf { it.version != skipped }
    }

    internal fun skipUpdate() {
        GamePreferences.get(this).edit().putString(GamePreferences.UPDATE_SKIPPED, update?.version).commit()
        update = null
    }

    internal fun showUpdateNotes() {
        val release = update ?: return
        question = Question(AppUpdater.plainNotes(release.notes).ifEmpty { getString(R.string.update_no_notes) }, getString(R.string.update_download),
            getString(R.string.update_title, release.version), ::downloadUpdate)
    }

    internal fun downloadUpdate() {
        val release = update ?: return
        if (updateWorker != null) return
        withoutGame {
            updateWaiting = null            // the download deletes it
            startUpdate(0) { running ->
                AppUpdater.download(applicationContext, release) { done, total ->
                    val percent = if (total > 0) (done * 100 / total).toInt() else 0
                    runOnUiThread { if (updateWorker === running) updatePercent = percent }
                }
            }
        }
    }

    private fun installWaiting() {
        val waiting = updateWaiting
        if (waiting != null && updateWorker == null && AppUpdater.mayInstall(this)) {
            updateWaiting = null
            startUpdate(100) { waiting }
        }
    }

    /* Checks the APK that `source` gives and hands it to Android's installer, if Android allows it already. All of it on a thread of its own: the
     * installer takes a copy of the whole file. */
    private fun startUpdate(percent: Int, source: (Thread) -> File) {
        updatePercent = percent
        val thread = Thread({
            val running = Thread.currentThread()
            var next: () -> Unit = {}
            try {
                val apk = source(running)
                AppUpdater.verify(this, apk)
                if (running.isInterrupted) return@Thread
                when {
                    !AppUpdater.mayInstall(this) -> next = { askToInstall(apk) }
                    inFront -> AppUpdater.install(this, apk)
                    // From Android 10 on the installer's window does not come up over other applications, and nobody is told: it waits for onResume.
                    else -> next = {
                        updateWaiting = apk
                        if (inFront) installWaiting()
                    }
                }
            } catch (e: Exception) {
                if (running.isInterrupted) return@Thread
                Log.w("LauncherActivity", "The update failed", e)
                next = { question = Question(getString(R.string.update_failed, reason(e)), getString(android.R.string.ok)) {} }
            }
            runOnUiThread {
                if (updateWorker !== running) return@runOnUiThread
                updateWorker = null
                updatePercent = -1
                next()
            }
        }, "update")
        updateWorker = thread
        thread.start()
    }

    internal fun cancelUpdate() {
        val running = updateWorker
        updateWorker = null
        updatePercent = -1
        running?.interrupt()
    }

    /* Only the first time. onResume goes on when the player comes back with the leave. */
    private fun askToInstall(apk: File) {
        question = Question(getString(R.string.update_permission_message), getString(R.string.update_permission_open), getString(R.string.update_permission_title)) {
            updateWaiting = apk
            try {
                startActivity(Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, Uri.parse("package:$packageName")))
            } catch (e: ActivityNotFoundException) {
                updateWaiting = null
                question = Question(getString(R.string.update_failed, reason(e)), getString(android.R.string.ok)) {}
            }
        }
    }

    private fun reason(e: Exception) = e.message ?: e.javaClass.simpleName

    // ---- the gamepads ----

    /* While a player's gamepad is waited for, the next button pressed on any is the answer. */
    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (event.action == KeyEvent.ACTION_UP && event.keyCode == swallowKeyUp) {
            swallowKeyUp = KeyEvent.KEYCODE_UNKNOWN
            return true
        }
        if (capturingSlot >= 0 && event.action == KeyEvent.ACTION_DOWN && GamepadSlots.isGamepad(event.device)) {
            GamepadSlots.assign(GamePreferences.get(this), capturingSlot, event.device.descriptor, event.device.name)
            capturingSlot = -1
            swallowKeyUp = event.keyCode
            padsChanged++
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    private companion object {
        const val GONE_WITHIN_MS = 2000L
        const val CARD_ASKED = "card_asked"
        const val UPDATE_WAITING = "update_waiting"
        /** What the images are, by Image.key; and those that are being looked at. */
        val known = mutableStateMapOf<String, GameImage.Check>()
        val asked = mutableSetOf<String>()
    }
}
