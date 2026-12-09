/*
Copyright (C) 2026 Q2Dday contributors

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

See the GNU General Public License in file COPYING for details.
*/

//
// Windows client updater.
//
// Checks the "nightly" release of the Q2Dday repository for a newer build
// (version.txt holds "rNNNN~sha"), downloads the Windows zip, checks it against
// the published SHA-256, extracts it, and on request copies its files (also
// those in subfolders such as dday/pics) over the install and restarts.
//
// If the running q2pro.exe is Authenticode signed, the new one must be too.
//
// Network work runs on a worker thread. The worker only touches atomics and
// its own static buffers; all console output happens on the main thread from
// CL_Update_Think().
//
// The player only presses ENTER: once to download a newer build and once more
// to install it. The same steps are available as console commands:
//   update           check for a newer build and download it
//   update install   apply the downloaded build and restart the client
//

#include "../client/client.h"

#if USE_CURL

#include <curl/curl.h>
#include <windows.h>
#include <wintrust.h>
#include <softpub.h>
#include <bcrypt.h>
#include "system/pthread.h"
#include "shared/atomic.h"

#define UPDATE_BASE_URL     "https://github.com/ddaychile/q2pro/releases/download/nightly"
#define UPDATE_VERSION_FILE "version.txt"
#define UPDATE_ZIP_FILE     "q2dday-windows-x64.zip"
#define UPDATE_HASH_FILE    "q2dday-windows-x64.zip.sha256"
#define UPDATE_OLD_SUFFIX   ".old"
#define UPDATE_MAX_FILES    128

// job_status values, shared between the worker and the main thread
enum {
    UPD_IDLE,
    UPD_RUNNING,
    UPD_OK,
    UPD_FAILED
};

// what a finished worker job found
enum {
    OUTCOME_NONE,
    OUTCOME_UPTODATE,
    OUTCOME_NEWER,      // newer build exists, not downloaded (automatic check)
    OUTCOME_READY       // newer build downloaded, extracted and verified
};

static cvar_t *cl_update_check;     // 1: check for updates at startup
static cvar_t *cl_update_url;       // base URL of the release assets

static atomic_int   job_status;
static atomic_int   job_progress;   // download percentage, 0..100
static atomic_int   job_downloading; // set once the zip transfer starts
static pthread_t    job_thread;
static bool         job_thread_valid;
static bool         job_download;   // worker should download, not just check
static bool         job_manual;     // started by the 'update' command
static int          job_outcome;
static int          remote_rev;
static char         job_error[256];
static char         job_url[1024];  // base URL, copied when the job starts

static char         staging_dir[MAX_OSPATH];  // holds the zip and extracted files
static bool         update_available;  // newer build found, ENTER downloads it
static bool         update_ready;      // downloaded, ENTER installs it

/*
=================
Helpers (worker thread)
=================
*/

static void job_fail(const char *msg)
{
    Q_strlcpy(job_error, msg, sizeof(job_error));
    atomic_store(&job_status, UPD_FAILED);
}

#define TEXT_SIZE   256

static size_t write_to_memory(void *ptr, size_t size, size_t nmemb, void *data)
{
    char *buf = data;
    size_t len = strlen(buf);
    size_t add = size * nmemb;

    if (len + add >= TEXT_SIZE)
        return 0;   // these files are tiny; anything bigger is wrong

    memcpy(buf + len, ptr, add);
    buf[len + add] = 0;
    return add;
}

static size_t write_to_file(void *ptr, size_t size, size_t nmemb, void *data)
{
    return fwrite(ptr, size, nmemb, data);
}

static int progress_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                       curl_off_t ultotal, curl_off_t ulnow)
{
    (void)clientp; (void)ultotal; (void)ulnow;
    // ignore the tiny body of the redirect that GitHub answers first
    if (dltotal > 65536) {
        int pct = (int)((dlnow * 100) / dltotal);
        atomic_store(&job_progress, pct > 100 ? 100 : pct);
    }
    return atomic_load(&job_status) == UPD_RUNNING ? 0 : 1;
}

static CURL *make_easy(const char *url)
{
    CURL *c = curl_easy_init();
    if (!c)
        return NULL;

    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);  // GitHub redirects to its CDN
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "q2dday-updater");
    return c;
}

// Downloads a small text file of the release into buf[TEXT_SIZE].
static bool fetch_text(const char *name, char *buf)
{
    char url[1100];

    buf[0] = 0;
    Q_snprintf(url, sizeof(url), "%s/%s", job_url, name);

    CURL *c = make_easy(url);
    if (!c)
        return false;

    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_to_memory);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, buf);

    CURLcode res = curl_easy_perform(c);
    curl_easy_cleanup(c);

    return res == CURLE_OK;
}

// Reads version.txt ("rNNNN~sha") and returns NNNN, or 0 on failure.
static int fetch_remote_rev(void)
{
    char buf[TEXT_SIZE];
    int rev = 0;

    if (!fetch_text(UPDATE_VERSION_FILE, buf) || sscanf(buf, "r%d", &rev) != 1 || rev <= 0)
        return 0;

    return rev;
}

// Writes the SHA-256 of a file as 64 lowercase hex digits.
static bool sha256_file(const char *path, char out[65])
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    byte digest[32], block[16384];
    bool ok = false;
    size_t n;
    FILE *f = fopen(path, "rb");

    if (!f)
        return false;

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) ||
        BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0))
        goto done;

    while ((n = fread(block, 1, sizeof(block), f)) > 0)
        if (BCryptHashData(hash, block, (ULONG)n, 0))
            goto done;

    if (ferror(f) || BCryptFinishHash(hash, digest, sizeof(digest), 0))
        goto done;

    for (int i = 0; i < 32; i++)
        Q_snprintf(out + i * 2, 3, "%02x", digest[i]);
    ok = true;

done:
    if (hash)
        BCryptDestroyHash(hash);
    if (alg)
        BCryptCloseAlgorithmProvider(alg, 0);
    fclose(f);
    return ok;
}

// Compares the zip with the "<hex>  <name>" line published next to it.
static bool verify_hash(const char *zip)
{
    char expected[TEXT_SIZE];
    char actual[65];

    return fetch_text(UPDATE_HASH_FILE, expected) && strlen(expected) >= 64 &&
           sha256_file(zip, actual) && !Q_strncasecmp(expected, actual, 64);
}

// Empties the extraction folder, so files of an older download are never installed.
static void remove_tree(const char *dir)
{
    char path[MAX_OSPATH];
    WIN32_FIND_DATAA fd;
    HANDLE find;

    Q_snprintf(path, sizeof(path), "%s\\*", dir);
    find = FindFirstFileA(path, &fd);
    if (find == INVALID_HANDLE_VALUE)
        return;

    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
            continue;
        Q_snprintf(path, sizeof(path), "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            remove_tree(path);
        else
            DeleteFileA(path);
    } while (FindNextFileA(find, &fd));
    FindClose(find);

    RemoveDirectoryA(dir);
}

static bool download_zip(const char *path)
{
    char url[1100];
    Q_snprintf(url, sizeof(url), "%s/%s", job_url, UPDATE_ZIP_FILE);

    FILE *f = fopen(path, "wb");
    if (!f)
        return false;

    CURL *c = make_easy(url);
    if (!c) {
        fclose(f);
        return false;
    }

    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_to_file);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, progress_cb);

    CURLcode res = curl_easy_perform(c);
    curl_easy_cleanup(c);

    if (fclose(f) != 0)
        res = CURLE_WRITE_ERROR;

    return res == CURLE_OK;
}

// Runs a command line hidden and waits for it. Returns true on exit code 0.
static bool run_hidden(const char *cmdline)
{
    char buf[2048];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 1;

    Q_strlcpy(buf, cmdline, sizeof(buf));  // CreateProcess may modify it

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    memset(&pi, 0, sizeof(pi));

    if (!CreateProcessA(NULL, buf, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, NULL, &si, &pi))
        return false;

    WaitForSingleObject(pi.hProcess, 120000);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    return code == 0;
}

// Windows 10 1803+ ships bsdtar as System32\tar.exe, which reads zip files.
static bool extract_zip(const char *zip, const char *dest)
{
    char sysdir[MAX_PATH];
    char cmd[2048];

    if (!GetSystemDirectoryA(sysdir, sizeof(sysdir)))
        return false;

    Q_snprintf(cmd, sizeof(cmd), "\"%s\\tar.exe\" -xf \"%s\" -C \"%s\"",
               sysdir, zip, dest);
    return run_hidden(cmd);
}

// Checks the Authenticode signature of a file. True only if it is signed by
// a chain that Windows trusts and the file has not been changed since.
static bool verify_signature(const char *path)
{
    WCHAR wpath[MAX_PATH];
    WINTRUST_FILE_INFO fi;
    WINTRUST_DATA wd;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    LONG res;

    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, MAX_PATH))
        return false;

    memset(&fi, 0, sizeof(fi));
    fi.cbStruct = sizeof(fi);
    fi.pcwszFilePath = wpath;

    memset(&wd, 0, sizeof(wd));
    wd.cbStruct = sizeof(wd);
    wd.dwUIChoice = WTD_UI_NONE;
    wd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wd.dwUnionChoice = WTD_CHOICE_FILE;
    wd.dwStateAction = WTD_STATEACTION_VERIFY;
    wd.pFile = &fi;

    res = WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wd);

    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wd);

    return res == ERROR_SUCCESS;
}

// Full update path, run on the worker thread.
static void *job_func(void *arg)
{
    (void)arg;

    int rev = fetch_remote_rev();
    if (!rev) {
        job_fail("no se pudo leer version.txt");
        return NULL;
    }
    remote_rev = rev;

    if (rev <= REVISION) {
        job_outcome = OUTCOME_UPTODATE;
        atomic_store(&job_status, UPD_OK);
        return NULL;
    }

    if (!job_download) {
        job_outcome = OUTCOME_NEWER;
        atomic_store(&job_status, UPD_OK);
        return NULL;
    }

    char zip[MAX_OSPATH];
    char files[MAX_OSPATH];
    Q_snprintf(zip, sizeof(zip), "%s\\%s", staging_dir, UPDATE_ZIP_FILE);
    Q_snprintf(files, sizeof(files), "%s\\files", staging_dir);

    CreateDirectoryA(staging_dir, NULL);
    remove_tree(files);
    CreateDirectoryA(files, NULL);
    DeleteFileA(zip);

    atomic_store(&job_downloading, 1);
    if (!download_zip(zip)) {
        job_fail("la descarga fallo (sin conexion?)");
        return NULL;
    }
    atomic_store(&job_progress, 100);

    if (!verify_hash(zip)) {
        job_fail("el paquete descargado no coincide con su SHA-256");
        return NULL;
    }

    if (!extract_zip(zip, files)) {
        job_fail("no se pudo descomprimir el paquete");
        return NULL;
    }

    char exe[MAX_OSPATH];
    Q_snprintf(exe, sizeof(exe), "%s\\q2pro.exe", files);
    if (GetFileAttributesA(exe) == INVALID_FILE_ATTRIBUTES) {
        job_fail("el paquete no contiene q2pro.exe");
        return NULL;
    }
    // once releases are signed, never accept an unsigned replacement
    char self[MAX_PATH];
    if (GetModuleFileNameA(NULL, self, sizeof(self)) && verify_signature(self) &&
        !verify_signature(exe)) {
        job_fail("la firma digital de q2pro.exe no es valida");
        return NULL;
    }

    job_outcome = OUTCOME_READY;
    atomic_store(&job_status, UPD_OK);
    return NULL;
}

/*
=================
Main thread
=================
*/

static void start_job(bool download, bool manual)
{
    if (job_thread_valid) {
        Com_Printf("Ya hay una comprobacion de actualizacion en curso.\n");
        return;
    }

    job_download = download;
    job_manual = manual;
    job_outcome = OUTCOME_NONE;
    job_error[0] = 0;
    Q_strlcpy(job_url, cl_update_url->string, sizeof(job_url));
    atomic_store(&job_progress, 0);
    atomic_store(&job_downloading, 0);
    atomic_store(&job_status, UPD_RUNNING);

    if (pthread_create(&job_thread, NULL, job_func, NULL)) {
        atomic_store(&job_status, UPD_IDLE);
        Com_EPrintf("No se pudo iniciar el hilo de actualizacion.\n");
        return;
    }
    job_thread_valid = true;
}

// Brings up the console so the ENTER prompt is visible. Never interrupts a game.
static void show_prompt(void)
{
    if (cls.state != ca_disconnected)
        return;

    UI_OpenMenu(UIMENU_NONE);
    Con_Popup(false);
}

// Called every frame. Reports progress and collects the finished job.
void CL_Update_Think(void)
{
    static int last_reported = -1;
    int status;

    if (!job_thread_valid)
        return;

    status = atomic_load(&job_status);
    if (status == UPD_RUNNING) {
        if (atomic_load(&job_downloading)) {
            int pct = atomic_load(&job_progress);
            if (pct != last_reported) {
                last_reported = pct;
                // '\r' makes the next print overwrite this line
                Com_Printf("Descargando actualizacion... %d%%\r", pct);
            }
        }
        return;
    }

    pthread_join(job_thread, NULL);
    job_thread_valid = false;
    last_reported = -1;
    atomic_store(&job_status, UPD_IDLE);

    if (status == UPD_FAILED) {
        if (job_manual) {
            Com_EPrintf("\nActualizacion fallida: %s.\n", job_error);
            if (remote_rev > REVISION) {
                update_available = true;
                Com_Printf("Presiona ENTER para reintentar.\n");
            }
        } else {
            Com_DPrintf("Comprobacion de actualizacion fallida: %s.\n", job_error);
        }
        return;
    }

    switch (job_outcome) {
    case OUTCOME_UPTODATE:
        if (job_manual)
            Com_Printf("Ya tienes la ultima version (r%d).\n", REVISION);
        break;
    case OUTCOME_NEWER:
        update_available = true;
        Com_Printf("\nHay una nueva version (r%d, tienes r%d).\n"
                   "Presiona ENTER para actualizar.\n", remote_rev, REVISION);
        show_prompt();
        break;
    case OUTCOME_READY:
        update_ready = true;
        Com_Printf("Descargando actualizacion... 100%%\n"
                   "Actualizacion lista.\n"
                   "Presiona ENTER para instalar y reiniciar.\n");
        show_prompt();
        break;
    default:
        break;
    }
}

// Full path of the directory that contains the running executable.
static bool get_exe_dir(char *out, size_t size)
{
    char path[MAX_PATH];
    char *slash;

    if (!GetModuleFileNameA(NULL, path, sizeof(path)))
        return false;

    slash = strrchr(path, '\\');
    if (!slash)
        return false;

    *slash = 0;
    Q_strlcpy(out, path, size);
    return true;
}

// Returns the part of the command line after the program name.
static const char *command_line_args(void)
{
    const char *cmd = GetCommandLineA();

    if (*cmd == '"') {
        cmd = strchr(cmd + 1, '"');
        if (!cmd)
            return "";
        cmd++;
    } else {
        while (*cmd && *cmd != ' ' && *cmd != '\t')
            cmd++;
    }

    while (*cmd == ' ' || *cmd == '\t')
        cmd++;

    return cmd;
}

// An antivirus or indexer can hold a file open for a moment, so retry for up
// to three seconds before giving up. GetLastError() is valid on failure.
static bool move_with_retry(const char *from, const char *to)
{
    for (int i = 0; i < 30; i++) {
        if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING))
            return true;
        Sys_Sleep(100);
    }
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING);
}

// Lists the files below root, as paths relative to it. False if there are too many.
static bool list_files(const char *root, const char *rel,
                       char names[][MAX_PATH], int *count)
{
    char path[MAX_OSPATH];
    WIN32_FIND_DATAA fd;
    HANDLE find;
    bool ok = true;

    Q_snprintf(path, sizeof(path), "%s\\%s*", root, rel);
    find = FindFirstFileA(path, &fd);
    if (find == INVALID_HANDLE_VALUE)
        return false;

    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            char sub[MAX_PATH];
            Q_snprintf(sub, sizeof(sub), "%s%s\\", rel, fd.cFileName);
            ok = list_files(root, sub, names, count);
        } else if (*count < UPDATE_MAX_FILES) {
            Q_snprintf(names[*count], MAX_PATH, "%s%s", rel, fd.cFileName);
            (*count)++;
        } else {
            ok = false;
        }
    } while (ok && FindNextFileA(find, &fd));
    FindClose(find);

    return ok;
}

// Creates the missing folders that lead to a file.
static void create_parent_dirs(char *path, size_t skip)
{
    for (char *p = path + skip; *p; p++) {
        if (*p == '\\') {
            *p = 0;
            CreateDirectoryA(path, NULL);
            *p = '\\';
        }
    }
}

// Replaces the files of the running install with the downloaded ones.
// Files that are in use are renamed to *.old first, which Windows allows
// even for a running exe or loaded dll. On any failure the renames and
// copies made so far are undone.
static void update_install_f(void)
{
    char exedir[MAX_OSPATH];
    char srcdir[MAX_OSPATH];
    static char names[UPDATE_MAX_FILES][MAX_PATH];
    bool moved[UPDATE_MAX_FILES] = { false };
    bool copied[UPDATE_MAX_FILES] = { false };
    int count = 0;
    bool ok = true;

    if (!update_ready) {
        Com_Printf("No hay ninguna actualizacion descargada. Escribe \"update\" primero.\n");
        return;
    }

    if (!get_exe_dir(exedir, sizeof(exedir))) {
        Com_EPrintf("No se pudo encontrar la carpeta del cliente.\n");
        return;
    }

    Q_snprintf(srcdir, sizeof(srcdir), "%s\\files", staging_dir);

    if (!list_files(srcdir, "", names, &count) || count == 0) {
        Com_EPrintf("El paquete descargado no tiene el formato esperado.\n");
        return;
    }

    // The game keeps its pack files open, which would block replacing them.
    FS_ReleasePacks();

    // Install, remembering what changed so it can be undone.
    for (int i = 0; ok && i < count; i++) {
        char dst[MAX_OSPATH], old[MAX_OSPATH], src[MAX_OSPATH];

        Q_snprintf(dst, sizeof(dst), "%s\\%s", exedir, names[i]);
        Q_snprintf(old, sizeof(old), "%s%s", dst, UPDATE_OLD_SUFFIX);
        Q_snprintf(src, sizeof(src), "%s\\%s", srcdir, names[i]);

        if (GetFileAttributesA(dst) != INVALID_FILE_ATTRIBUTES) {
            if (!move_with_retry(dst, old)) {
                Com_EPrintf("No se pudo apartar %s (error %lu).\n", names[i], GetLastError());
                ok = false;
                break;
            }
            moved[i] = true;
        }

        create_parent_dirs(dst, strlen(exedir) + 1);
        if (!CopyFileA(src, dst, FALSE)) {
            Com_EPrintf("No se pudo copiar %s.\n", names[i]);
            ok = false;
            break;
        }
        copied[i] = true;
    }

    if (!ok) {
        // Roll back in reverse order.
        for (int i = count - 1; i >= 0; i--) {
            char dst[MAX_OSPATH], old[MAX_OSPATH];

            Q_snprintf(dst, sizeof(dst), "%s\\%s", exedir, names[i]);
            Q_snprintf(old, sizeof(old), "%s%s", dst, UPDATE_OLD_SUFFIX);

            if (copied[i])
                DeleteFileA(dst);
            if (moved[i])
                MoveFileExA(old, dst, MOVEFILE_REPLACE_EXISTING);
        }
        FS_Restart(true);
        Com_EPrintf("Actualizacion cancelada; se restauraron los archivos anteriores.\n");
        return;
    }

    // Drop the backups. The ones still in use (exe, dll) go at the next start.
    for (int i = 0; i < count; i++) {
        if (moved[i]) {
            char old[MAX_OSPATH];
            Q_snprintf(old, sizeof(old), "%s\\%s%s", exedir, names[i], UPDATE_OLD_SUFFIX);
            DeleteFileA(old);
        }
    }

    // Reload the packs: quitting saves the config, which needs the filesystem.
    FS_Restart(true);

    // Start the new client with the same arguments, then quit this one.
    char exe[MAX_OSPATH];
    char cmd[4096];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;

    Q_snprintf(exe, sizeof(exe), "%s\\q2pro.exe", exedir);
    Q_snprintf(cmd, sizeof(cmd), "\"%s\" %s", exe, command_line_args());

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));

    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, exedir, &si, &pi)) {
        Com_EPrintf("Actualizacion instalada, pero no se pudo reiniciar. Abre q2pro.exe a mano.\n");
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    update_ready = false;
    Com_Quit(NULL, ERR_DISCONNECT);
}

static void update_f(void)
{
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "install")) {
        update_install_f();
        return;
    }

    UI_OpenMenu(UIMENU_NONE);
    Con_Popup(false);

    if (update_ready) {
        Com_Printf("Actualizacion lista. Presiona ENTER para instalar y reiniciar.\n");
        return;
    }

    update_available = false;
    start_job(true, true);
}

/*
=================
CL_Update_Enter

ENTER on an empty console line. Returns true if the updater used the key.
=================
*/
bool CL_Update_Enter(void)
{
    if (job_thread_valid)
        return false;

    if (update_ready) {
        update_install_f();
        return true;
    }

    if (update_available) {
        update_available = false;
        start_job(true, true);
        return true;
    }

    return false;
}

// Deletes the exe and dll backups left by a previous update.
static void cleanup_old_files(const char *ext)
{
    char exedir[MAX_OSPATH];
    char pattern[MAX_OSPATH];
    WIN32_FIND_DATAA fd;
    HANDLE find;

    if (!get_exe_dir(exedir, sizeof(exedir)))
        return;

    Q_snprintf(pattern, sizeof(pattern), "%s\\*%s%s", exedir, ext, UPDATE_OLD_SUFFIX);
    find = FindFirstFileA(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE)
        return;

    do {
        char path[MAX_OSPATH];
        Q_snprintf(path, sizeof(path), "%s\\%s", exedir, fd.cFileName);
        DeleteFileA(path);   // may fail while the previous client is still exiting
    } while (FindNextFileA(find, &fd));
    FindClose(find);
}

/*
=================
CL_Update_Init
=================
*/
void CL_Update_Init(void)
{
    char temp[MAX_PATH];

    cl_update_check = Cvar_Get("cl_update_check", "1", CVAR_ARCHIVE);
    cl_update_url = Cvar_Get("cl_update_url", UPDATE_BASE_URL, 0);

    Cmd_AddCommand("update", update_f);

    cleanup_old_files(".exe");
    cleanup_old_files(".dll");

    if (!GetTempPathA(sizeof(temp), temp))
        return;
    Q_snprintf(staging_dir, sizeof(staging_dir), "%sq2dday-update", temp);

    // Automatic check at every start, unless turned off.
    if (cl_update_check->integer)
        start_job(false, false);
}

#endif  // USE_CURL
