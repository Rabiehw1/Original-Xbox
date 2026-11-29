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

std::string ReadLog(const char *path)
{
    gchar *contents = NULL;
    gsize length = 0;
    if (!g_file_get_contents(path, &contents, &length, NULL)) {
        return std::string();
    }
    std::string out(contents, length);
    g_free(contents);
    if (out.size() > max_log_bytes) {
        gsize half = max_log_bytes / 2;
        out = out.substr(0, half) +
              "\n\n[... log shortened for upload ...]\n\n" +
              out.substr(out.size() - half);
    }
    return out;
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

    const char *suffix = previous ? ".prev" : "";
    g_autofree char *session_name = g_strdup_printf("last-session%s.json", suffix);
    g_autofree char *session_path = g_build_filename(dir, session_name, NULL);
    std::string session_text = ReadLog(session_path);
    json session = json::parse(session_text, nullptr, false);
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
    std::string done = ReadLog(marker);
    if (previous && done.find(started + "\n") != std::string::npos) {
        return;
    }

    std::string folder = "logs/" + FolderStamp(started) + "_" +
                         commit.substr(0, 10);
    if (!previous) {
        g_autoptr(GDateTime) now = g_date_time_new_now_utc();
        g_autofree char *stamp = g_date_time_format(now, "%H-%M-%S");
        folder += std::string("/snapshot-") + stamp;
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

    const char *files[] = { "last-session", "coppermine", "firmware" };
    const char *exts[] = { ".json", ".log", ".log" };
    int uploaded = 0;
    for (int i = 0; i < 3; i++) {
        g_autofree char *local = g_strdup_printf("%s%s%s", files[i], suffix, exts[i]);
        g_autofree char *path = g_build_filename(dir, local, NULL);
        if (!g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
            continue;
        }
        std::string text = i == 0 ? session_text : ReadLog(path);
        g_autofree char *encoded = g_base64_encode(
            (const guchar *)text.data(), text.size());
        std::string remote = folder + "/" + files[i] + exts[i];
        json body = {
            {"message", "Logs: " + started + " (" + commit.substr(0, 10) + ")"},
            {"content", encoded},
            {"branch", branch},
        };
        json reply;
        int status = api.Call("PUT", "/contents/" + remote, &body, &reply);
        if (status != 201 && status != 200) {
            SetStatus("Log upload failed for " + remote + " (HTTP " +
                      std::to_string(status) + ")");
            return;
        }
        uploaded++;
    }

    if (previous) {
        done += started + "\n";
        g_file_set_contents(marker, done.c_str(), done.size(), NULL);
    }
    SetStatus("Uploaded " + std::to_string(uploaded) + " log files to " +
              branch + ":" + folder);
}
