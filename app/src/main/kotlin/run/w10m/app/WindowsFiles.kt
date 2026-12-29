package run.w10m.app

import android.content.Context
import android.net.Uri
import android.os.SystemClock
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.IOException

/**
 * Direct in-app file transfer (import/export with `C:\Data\Users\Public`) and Windows app sideloading
 * (`.appx`, `.appxbundle`, `.msix`, `.msixbundle`, `.xap`) via `C:\Programs\W10M\setup.exe sideload`.
 *
 * Works on every Android device, including OEM ROMs whose system Files app hides third-party `DocumentsProvider` roots.
 */
class WindowsFiles(private val context: Context, private val windows: Windows) {
    private val prefs = context.getSharedPreferences("choices", Context.MODE_PRIVATE)

    /** Whether Developer mode (sideloading) is enabled on the Files & apps page. Off by default. */
    var developerMode: Boolean
        get() = prefs.getBoolean("developer_mode", false)
        set(on) = prefs.edit().putBoolean("developer_mode", on).apply()

    data class InstallSummary(
        val succeeded: List<String>,
        val failed: List<Pair<String, String>>,
    )

    val folders = listOf("Downloads", "Documents", "Pictures", "Music", "Videos")

    /** Resolves `C:\Data\Users\Public` case-insensitively, or null if Windows has not been unpacked yet. */
    fun publicRoot(): File? {
        if (!windows.isImageInstalled() || !windows.drive.isDirectory) return null
        val dir = listOf("Data", "Users", "Public").fold(windows.drive as File?) { at, name ->
            at?.let { findChild(it, name) }
        }
        return dir?.takeIf { it.isDirectory }
    }

    /** Resolves or creates a top-level folder under `C:\Data\Users\Public` (e.g. `Downloads`). */
    fun folder(name: String): File? {
        val base = publicRoot() ?: return null
        val existing = findChild(base, name)
        if (existing != null && existing.isDirectory) return existing
        val created = File(base, name)
        return if (created.mkdirs() || created.isDirectory) created else null
    }

    /** Lists user-visible files inside `C:\Data\Users\Public\<folderName>`, newest first. */
    fun listFiles(folderName: String): List<File> {
        val dir = folder(folderName) ?: return emptyList()
        return dir.listFiles().orEmpty()
            .filter { it.isFile && !isInternalFile(it.name) }
            .sortedByDescending { it.lastModified() }
    }

    /** Copies one or more Android document URIs into `C:\Data\Users\Public\<folderName>`. */
    fun importUris(
        uris: List<Uri>,
        folderName: String,
        onProgress: (index: Int, total: Int, name: String) -> Unit,
    ): List<File> {
        val dir = folder(folderName) ?: throw IOException(context.getString(R.string.files_no_windows))
        val imported = mutableListOf<File>()
        val buf = ByteArray(1 shl 18) // 256 KB
        uris.forEachIndexed { idx, uri ->
            val rawName = displayNameOf(uri)
            val dest = uniqueFile(dir, rawName)
            onProgress(idx, uris.size, dest.name)
            val part = File(dir, ".w10m-import-${System.nanoTime()}.part")
            try {
                context.contentResolver.openInputStream(uri)?.use { input ->
                    FileOutputStream(part).use { out ->
                        while (true) {
                            val n = input.read(buf)
                            if (n < 0) break
                            out.write(buf, 0, n)
                        }
                        out.fd.sync()
                    }
                } ?: throw IOException("Cannot open $rawName")
                if (!part.renameTo(dest)) throw IOException("Cannot save ${dest.name}")
                imported += dest
            } finally {
                if (part.exists()) part.delete()
            }
        }
        notifyFolderChanged(dir)
        return imported
    }

    /** Exports a file from Windows' public directory out to an Android document URI (`ACTION_CREATE_DOCUMENT`). */
    fun exportFile(source: File, targetUri: Uri) {
        if (!isInsidePublic(source) || !source.isFile) throw IOException("Invalid source file")
        val buf = ByteArray(1 shl 18)
        FileInputStream(source).use { input ->
            context.contentResolver.openOutputStream(targetUri, "w")?.use { out ->
                while (true) {
                    val n = input.read(buf)
                    if (n < 0) break
                    out.write(buf, 0, n)
                }
                out.flush()
            } ?: throw IOException("Cannot open destination")
        }
    }

    /** Deletes a user file inside `C:\Data\Users\Public\<folder>`, never touching top-level Windows folders. */
    fun deleteFile(file: File): Boolean {
        val base = publicRoot() ?: return false
        if (!isInsidePublic(file) || file.parentFile?.canonicalFile == base.canonicalFile) return false
        val parent = file.parentFile
        val ok = file.delete()
        if (ok && parent != null) notifyFolderChanged(parent)
        return ok
    }

    /**
     * Installs one or more `.appx` / `.appxbundle` / `.msix` / `.msixbundle` / `.xap` packages inside the running
     * Windows session by invoking `C:\Programs\W10M\setup.exe sideload`. Framework dependencies are ordered first.
     */
    fun installPackages(
        session: Session,
        files: List<File>,
        onProgress: (index: Int, total: Int, name: String) -> Unit,
    ): InstallSummary {
        val base = publicRoot() ?: return InstallSummary(emptyList(), listOf("" to context.getString(R.string.files_no_windows)))
        val req = File(base, INSTALL_REQ)
        val res = File(base, INSTALL_RES)
        val ordered = files.sortedWith(compareByDescending<File> { isFrameworkPackage(it.name) }.thenBy { it.name.lowercase() })
        val okList = mutableListOf<String>()
        val errList = mutableListOf<Pair<String, String>>()

        ordered.forEachIndexed { idx, file ->
            onProgress(idx, ordered.size, file.name)
            val link = session.link
            if (session.state != Session.State.Running || link == null) {
                errList += file.name to context.getString(R.string.files_windows_not_running)
                return@forEachIndexed
            }
            val rel = file.canonicalPath.removePrefix(base.canonicalPath).trimStart('/').replace('/', '\\')
            val winPath = "C:\\Data\\Users\\Public\\$rel"
            res.delete()
            File(base, "$INSTALL_REQ.tmp").apply {
                writeText("$winPath\r\n", Charsets.UTF_8)
                renameTo(req)
            }
            link.start("--no-console\t--system\tC:\\Programs\\W10M\\setup.exe\tsideload")
            val deadline = SystemClock.uptimeMillis() + INSTALL_TIMEOUT_MS
            while (!res.isFile && SystemClock.uptimeMillis() < deadline && session.state == Session.State.Running) {
                Thread.sleep(250)
            }
            if (!res.isFile) {
                errList += file.name to context.getString(R.string.files_install_timeout)
            } else {
                val text = runCatching { res.readText(Charsets.UTF_8).trim() }.getOrDefault("")
                if (text.startsWith("OK")) {
                    okList += file.name
                } else {
                    val reason = text.removePrefix("ERR").trim().ifEmpty { context.getString(R.string.files_install_unknown_error) }
                    errList += file.name to reason
                }
            }
            req.delete()
            res.delete()
        }
        return InstallSummary(okList, errList)
    }

    private fun displayNameOf(uri: Uri): String {
        val fromQuery = runCatching {
            context.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                if (c.moveToFirst()) c.getString(0) else null
            }
        }.getOrNull()
        return fromQuery?.takeIf { it.isNotBlank() } ?: uri.lastPathSegment?.substringAfterLast('/') ?: "file"
    }

    private fun uniqueFile(dir: File, wish: String): File {
        val name = SharedFiles.named(wish)
        val taken = dir.list().orEmpty().map { it.lowercase() }.toSet()
        val dot = name.lastIndexOf('.').takeIf { it > 0 } ?: name.length
        return File(
            dir,
            generateSequence(0) { it + 1 }
                .map { if (it == 0) name else "${name.substring(0, dot)} ($it)${name.substring(dot)}" }
                .first { it.lowercase() !in taken },
        )
    }

    private fun findChild(parent: File, name: String): File? =
        File(parent, name).takeIf { it.exists() } ?: parent.listFiles()?.firstOrNull { it.name.equals(name, ignoreCase = true) }

    private fun isInsidePublic(file: File): Boolean {
        val base = publicRoot()?.canonicalPath ?: return false
        val real = runCatching { file.canonicalPath }.getOrNull() ?: return false
        return real.startsWith("$base/")
    }

    private fun notifyFolderChanged(dir: File) {
        val base = publicRoot() ?: return
        val id = dir.canonicalPath.removePrefix(base.canonicalPath).trim('/').ifEmpty { "." }
        val uri = DocumentsContract.buildChildDocumentsUri("${context.packageName}.files", id)
        context.contentResolver.notifyChange(uri, null)
    }

    companion object {
        const val INSTALL_REQ = ".w10m-install.req"
        const val INSTALL_RES = ".w10m-install.res"
        private const val INSTALL_TIMEOUT_MS = 180_000L

        private val APP_EXTS = setOf("appx", "appxbundle", "msix", "msixbundle", "xap")
        private val FRAMEWORK_HINTS = listOf("vclibs", "net.native", "winjs", "ui.xaml", "services.store", "advertising", "directx")

        fun isAppPackage(name: String): Boolean =
            name.substringAfterLast('.', "").lowercase() in APP_EXTS

        fun isFrameworkPackage(name: String): Boolean {
            val low = name.lowercase()
            return FRAMEWORK_HINTS.any { it in low }
        }

        fun isInternalFile(name: String): Boolean =
            name.equals("desktop.ini", ignoreCase = true) || name.startsWith(".w10m-")
    }
}
