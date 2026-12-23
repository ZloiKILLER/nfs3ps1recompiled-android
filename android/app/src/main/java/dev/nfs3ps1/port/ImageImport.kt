package dev.nfs3ps1.port

import android.content.Context
import android.net.Uri
import android.os.Handler
import android.os.Looper
import android.provider.OpenableColumns
import android.system.ErrnoException
import android.system.OsConstants
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.util.zip.ZipException

/** Brings the image the player has picked into the game's folder. It belongs to no activity, so it goes on while the launcher is made anew. */
internal object ImageImport {
    /* One import. A provider that hangs cannot be interrupted, so one that is cancelled is just left alone with a file of its own. */
    private class Job(val part: String) {
        @Volatile var cancelled = false
    }

    private var job: Job? = null
    private var count = 0

    /** Of the picked file; -1 while nothing is brought in, 100 while the image is looked at. */
    var percent by mutableIntStateOf(-1)
        private set
    /** How the last one ended, in words; null if there is nothing to say. */
    var problem by mutableStateOf<String?>(null)
        private set

    private val ui = Handler(Looper.getMainLooper())

    val busy get() = percent >= 0

    fun cancel() {
        job?.cancelled = true
        job = null
        percent = -1
    }

    fun forget() { problem = null }

    /** `context` is the launcher, for its words; it is not kept longer than this. */
    fun start(context: Context, picked: Uri) {
        if (busy) return
        val now = Job("import${count++}.part")
        job = now
        problem = null
        percent = 0
        val application = context.applicationContext
        Thread({
            val said = try {
                bring(application, picked, now)
            } catch (e: Exception) {
                val words = Language.wrap(application)
                when {
                    now.cancelled -> null
                    e is ImageSource.Refused -> words.getString(
                        if (e.why == ImageSource.Refusal.ARCHIVE) R.string.import_archive else R.string.import_empty_zip)
                    e is ZipException -> words.getString(R.string.import_bad_zip)
                    full(e) -> words.getString(R.string.import_no_room)
                    else -> words.getString(R.string.import_failed, e.message ?: e.javaClass.simpleName)
                }
            } finally {
                application.getExternalFilesDir(null)?.let { File(it, now.part).delete() }
            }
            ui.post {
                if (job == now) {
                    problem = said
                    job = null
                    percent = -1
                }
            }
        }, "image import").start()
    }

    /** What an import left behind that was ended together with the application. */
    fun tidy(context: Context) {
        if (!busy && count == 0)
            context.getExternalFilesDir(null)?.listFiles { file -> file.name.matches(Regex("import\\d+\\.part")) }?.forEach { it.delete() }
    }

    private fun full(e: Throwable): Boolean =
        generateSequence(e) { it.cause }.any { it is ErrnoException && it.errno == OsConstants.ENOSPC }

    /** Why it is not taken, or null. */
    private fun bring(context: Context, picked: Uri, job: Job): String? {
        val words = Language.wrap(context)
        val folder = context.getExternalFilesDir(null) ?: throw IOException(words.getString(R.string.import_no_folder))
        var name = ""
        var size = 0L
        context.contentResolver.query(picked, arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE), null, null, null)?.use {
            if (it.moveToFirst()) {
                name = it.getString(0) ?: ""
                size = if (it.isNull(1)) 0 else it.getLong(1)
            }
        }
        if (size > folder.usableSpace) return words.getString(R.string.import_no_room)
        val part = File(folder, job.part)
        val raw = context.contentResolver.openInputStream(picked) ?: throw IOException(name)
        val kind = raw.use {
            ImageSource.open(raw, name).use { source ->
                FileOutputStream(part).use { out ->
                    val buffer = ByteArray(1 shl 18)
                    while (true) {
                        if (job.cancelled) return null
                        val count = source.data.read(buffer)
                        if (count < 0) break
                        out.write(buffer, 0, count)
                        val now = if (size > 0) (source.read() * 99 / size).toInt().coerceIn(0, 99) else 0
                        if (now != percent) ui.post { if (this.job == job) percent = now }
                    }
                    out.fd.sync()
                }
                source.kind
            }
        }
        ui.post { if (this.job == job) percent = 100 }
        val check = GameImage.check(part, Texts.of(context))
        if (job.cancelled) return null
        if (!check.right) return check.why
        val image = GameImage.place(folder, check.serial, kind, part.length())
        if (!part.renameTo(image)) throw IOException(image.name)
        GamePreferences.get(context).edit().putString(GamePreferences.IMAGE, image.name).commit()
        return null
    }
}
