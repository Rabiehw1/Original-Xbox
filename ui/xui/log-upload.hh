/*
 * Upload Coppermine's logs to the project's GitHub repository
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#pragma once

#include <atomic>
#include <mutex>
#include <string>

#include "common.hh"
extern "C" {
#include "qemu/thread.h"
}

class LogUploader {
public:
    /* Upload the logs of the session before this one, once. Runs in the
     * background; does nothing without a token or when disabled. */
    void UploadPreviousSession();
    /* Upload the logs of the running session as they are now. */
    void UploadCurrentSession();

    bool IsBusy() const { return m_busy; }
    std::string Status();

private:
    void Start(bool previous);
    static void *Worker(void *arg);
    void Run(bool previous);
    void SetStatus(const std::string &s);

    std::atomic<bool> m_busy{false};
    std::mutex m_lock;
    std::string m_status;
    QemuThread m_thread;
    bool m_previous = false;
};

extern LogUploader g_log_uploader;
