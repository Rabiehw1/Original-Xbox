/*
 * Upload Coppermine's logs to the project's GitHub repository
 *
 * Each session's logs go to <branch>/logs/<started>_<commit>/ through the
 * GitHub contents API, so they can be read on GitHub instead of on the
 * machine that ran the session. The branch is created (with no history
 * shared with the code) the first time it is needed.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "log-upload.hh"

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "qemu/http.h"
#include "ui/coppermine-log.h"
#include "coppermine-version.h"

using json = nlohmann::json;

LogUploader g_log_uploader;

/* The contents API accepts up to 100 MB; keep uploads well under that.
 * A longer log keeps its first and last parts. */
static constexpr gsize max_log_bytes = 16 * 1024 * 1024;
static constexpr char shortened_marker[] =
    "\n\n[... log shortened for upload ...]\n\n";

static constexpr char uploaded_marker[] = "uploaded-sessions.txt";

std::string LogUploader::Status()
{
    std::lock_guard<std::mutex> guard(m_lock);
    return m_status;
}

void LogUploader::SetStatus(const std::string &s)
{
    std::lock_guard<std::mutex> guard(m_lock);
    m_status = s;
    fprintf(stderr, "log upload: %s\n", s.c_str());
}

void LogUploader::UploadPreviousSession()
{
    Start(true);
}

void LogUploader::UploadCurrentSession()
{
    Start(false);
}

void LogUploader::Start(bool previous)
{
    if (!g_config.general.log_upload.enabled) {
        return;
    }
    if (!g_config.general.log_upload.token ||
        !*g_config.general.log_upload.token) {
        SetStatus("No GitHub token set (Settings > General > Log upload).");
        return;
    }
    bool expected = false;
    if (!m_busy.compare_exchange_strong(expected, true)) {
        return;
    }
    m_previous = previous;
    qemu_thread_create(&m_thread, "log_upload", &LogUploader::Worker, this,
                       QEMU_THREAD_DETACHED);
}

void *LogUploader::Worker(void *arg)
{
    LogUploader *self = static_cast<LogUploader *>(arg);
    self->Run(self->m_previous);
    self->m_busy = false;
    return NULL;
}

namespace {

struct Api {
    std::string base;
    std::vector<std::string> header_strings;
    std::vector<const char *> headers;

    explicit Api(const char *repo, const char *token)
    {
        base = std::string("https://api.github.com/repos/") + repo;
        header_strings = {
            std::string("Authorization: Bearer ") + token,
            "Accept: application/vnd.github+json",
            "X-GitHub-Api-Version: 2022-11-28",
            "Content-Type: application/json",
        };
        for (auto &h : header_strings) {
            headers.push_back(h.c_str());
        }
        headers.push_back(nullptr);
    }

    int Call(const char *method, const std::string &path, const json *body,
             json *reply)
    {
        g_autoptr(GByteArray) data = g_byte_array_new();
        std::string text = body ? body->dump() : std::string();
        int status = http_request(method, (base + path).c_str(),
                                  headers.data(), body ? text.c_str() : NULL,
                                  data, NULL);
        if (reply) {
            *reply = json::parse(std::string((const char *)data->data,
                                             data->len),
                                 nullptr, false);
        }
        return status;
    }
};

enum class LogRead { Ok, Missing, Error };

LogRead ReadLog(const char *path, std::string &out)
{
#ifdef _WIN32
    g_autofree gunichar2 *wide_path = g_utf8_to_utf16(path, -1, NULL, NULL, NULL);
    if (!wide_path) {
        return LogRead::Error;
    }

    // The live firmware log is open for writing by the debug chardev.
    HANDLE file = CreateFileW(reinterpret_cast<const wchar_t *>(wide_path),
                              GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
                              FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ?
               LogRead::Missing : LogRead::Error;
    }

    auto append = [&](DWORD length) {
        const auto start = out.size();
        out.resize(start + length);
        DWORD read = 0;
        return ReadFile(file, out.data() + start, length, &read, NULL) &&
               read == length;
    };

    out.clear();
    LARGE_INTEGER size;
    // Limit the snapshot to the size observed when the file was opened.
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart >= 0;
    if (ok && static_cast<guint64>(size.QuadPart) > max_log_bytes) {
        const DWORD half = max_log_bytes / 2;
        LARGE_INTEGER tail;
        tail.QuadPart = size.QuadPart - half;
        out.reserve(max_log_bytes + sizeof(shortened_marker) - 1);
        ok = append(half) && SetFilePointerEx(file, tail, NULL, FILE_BEGIN);
        if (ok) {
            out += shortened_marker;
            ok = append(half);
        }
    } else if (ok && size.QuadPart != 0) {
        ok = append(static_cast<DWORD>(size.QuadPart));
    }
    CloseHandle(file);
    return ok ? LogRead::Ok : LogRead::Error;
#else
    gchar *contents = NULL;
    gsize length = 0;
    g_autoptr(GError) error = NULL;
    if (!g_file_get_contents(path, &contents, &length, &error)) {
        return g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT) ?
               LogRead::Missing : LogRead::Error;
    }
    if (length > max_log_bytes) {
        const gsize half = max_log_bytes / 2;
        out.reserve(max_log_bytes + sizeof(shortened_marker) - 1);
        out.assign(contents, half);
        out += shortened_marker;
        out.append(contents + length - half, half);
    } else {
        out.assign(contents, length);
    }
    g_free(contents);
    return LogRead::Ok;
#endif
}

/* "2026-11-29T12:52:52Z" -> "2026-11-29T12-52-52Z" */
std::string FolderStamp(std::string started)
{
    for (char &c : started) {
        if (c == ':') {
            c = '-';
        }
    }
    return started;
}

bool EnsureBranch(Api &api, const std::string &branch, std::string &error)
{
    json reply;
    int status = api.Call("GET", "/branches/" + branch, nullptr, &reply);
    if (status == 200) {
        return true;
    }
    if (status != 404) {
        error = "GitHub refused the token (HTTP " + std::to_string(status) + ")";
        return false;
    }

    json tree = {{"tree", json::array({{
        {"path", "README.md"}, {"mode", "100644"}, {"type", "blob"},
        {"content", "# Coppermine session logs\n\nUploaded by Coppermine "
                    "after each session. One folder per session.\n"},
    }})}};
    if (api.Call("POST", "/git/trees", &tree, &reply) != 201) {
        error = "could not create the logs branch (tree)";
        return false;
    }
    json commit = {{"message", "Start the logs branch"},
                   {"tree", reply.value("sha", "")},
                   {"parents", json::array()}};
    if (api.Call("POST", "/git/commits", &commit, &reply) != 201) {
        error = "could not create the logs branch (commit)";
        return false;
    }
    json ref = {{"ref", "refs/heads/" + branch}, {"sha", reply.value("sha", "")}};
    if (api.Call("POST", "/git/refs", &ref, &reply) != 201) {
        error = "could not create the logs branch (ref)";
        return false;
    }
    return true;
}

}  // namespace

void LogUploader::Run(bool previous)
{
    const char *dir = coppermine_log_dir();
    if (!dir) {
        SetStatus("No logs folder.");
        return;
    }

    const char *files[] = {
        "last-session", "coppermine", "firmware", "gpu-trace", "gpu-trace-earlier"
    };
    const char *exts[] = { ".json", ".log", ".log", ".log", ".log" };
    std::string logs[G_N_ELEMENTS(files)];
    bool present[G_N_ELEMENTS(files)] = {true};

    const char *suffix = previous ? ".prev" : "";
    g_autofree char *session_name = g_strdup_printf("last-session%s.json", suffix);
    g_autofree char *session_path = g_build_filename(dir, session_name, NULL);
    if (ReadLog(session_path, logs[0]) == LogRead::Error) {
        SetStatus(std::string("Log upload failed: could not read ") + session_name);
        return;
    }
    json session = json::parse(logs[0], nullptr, false);
    if (session.is_discarded() || !session.is_object()) {
        if (!previous) {
            SetStatus("This session has no session record yet.");
        }
        return;
    }
    std::string started = session.value("started", "");
    std::string commit = session.value("commit", "");
    if (started.empty()) {
        return;
    }

    g_autofree char *marker = g_build_filename(dir, uploaded_marker, NULL);
    std::string done;
    if (previous) {
        if (ReadLog(marker, done) == LogRead::Error) {
            SetStatus(std::string("Log upload failed: could not read ") +
                      uploaded_marker);
            return;
        }
        if (done.find(started + "\n") != std::string::npos) {
            return;
        }
    }

    std::string folder = "logs/" + FolderStamp(started) + "_" +
                         commit.substr(0, 10);
    if (!previous) {
        g_autoptr(GDateTime) now = g_date_time_new_now_utc();
        g_autofree char *stamp = g_date_time_format(now, "%H-%M-%S");
        folder += std::string("/snapshot-") + stamp;
    }

    std::string unreadable;
    for (gsize i = 1; i < G_N_ELEMENTS(files); i++) {
        g_autofree char *local = g_strdup_printf("%s%s%s", files[i], suffix, exts[i]);
        g_autofree char *path = g_build_filename(dir, local, NULL);
        const LogRead result = ReadLog(path, logs[i]);
        if (result == LogRead::Error) {
            if (!unreadable.empty()) {
                unreadable += ", ";
            }
            unreadable += local;
        }
        present[i] = result == LogRead::Ok;
    }

    Api api(g_config.general.log_upload.repo,
            g_config.general.log_upload.token);
    std::string branch = g_config.general.log_upload.branch;
    std::string error;
    SetStatus("Uploading logs...");
    if (!EnsureBranch(api, branch, error)) {
        SetStatus("Log upload failed: " + error);
        return;
    }

    int uploaded = 0;
    std::string failed;
    for (gsize i = 0; i < G_N_ELEMENTS(files); i++) {
        if (!present[i]) {
            continue;
        }
        g_autofree char *encoded = g_base64_encode(
            (const guchar *)logs[i].data(), logs[i].size());
        const std::string filename = std::string(files[i]) + exts[i];
        const std::string remote = folder + "/" + filename;
        json body = {
            {"message", "Logs: " + started + " (" + commit.substr(0, 10) + ")"},
            {"content", encoded},
            {"branch", branch},
        };
        json reply;
        int status = -1;
        /* GitHub refuses commits to a branch that arrive too quickly
         * (409) and sometimes fails a request (5xx, or no response).
         * Retry a few times before giving up on this file. */
        for (int attempt = 0; attempt < 4; attempt++) {
            if (attempt) {
                g_usleep((1u << attempt) * G_USEC_PER_SEC / 2);
            }
            status = api.Call("PUT", "/contents/" + remote, &body, &reply);
            if (status == 200 || status == 201 || status == 422 ||
                (status >= 400 && status < 500 && status != 409 &&
                 status != 429)) {
                break;
            }
        }
        if (status == 409 || status == 422) {
            // A previous partial upload may have created this file already.
            g_autofree char *ref = g_uri_escape_string(branch.c_str(), NULL, FALSE);
            if (api.Call("GET", "/contents/" + folder + "?ref=" + ref,
                         nullptr, &reply) == 200 && reply.is_array()) {
                for (const auto &entry : reply) {
                    if (entry.is_object() && entry.value("name", "") == filename &&
                        !entry.value("sha", "").empty()) {
                        body["sha"] = entry["sha"];
                        status = api.Call("PUT", "/contents/" + remote, &body, nullptr);
                        break;
                    }
                }
            }
        }
        if (status != 201 && status != 200) {
            /* Keep going: the other files are still worth having. */
            if (!failed.empty()) {
                failed += ", ";
            }
            failed += filename + " (HTTP " + std::to_string(status) + ")";
            continue;
        }
        uploaded++;
    }

    if (previous && unreadable.empty() && failed.empty()) {
        done += started + "\n";
        g_file_set_contents(marker, done.c_str(), done.size(), NULL);
    }
    std::string status = "Uploaded " + std::to_string(uploaded) + " log files to " +
                         branch + ":" + folder;
    if (!unreadable.empty()) {
        status += ". Could not read " + unreadable;
    }
    if (!failed.empty()) {
        status += ". Upload failed for " + failed;
    }
    SetStatus(status);
}
