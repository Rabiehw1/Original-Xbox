/*
 * Coppermine log files and session status
 *
 * Copyright (c) 2026 Coppermine contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef COPPERMINE_LOG_H
#define COPPERMINE_LOG_H

/*
 * Files, all in <settings base path>/logs/ (format in README.md, "Logs"):
 *   coppermine.log         everything the emulator prints (stdout and stderr)
 *   firmware.log           everything the guest firmware writes to port 0xE9
 *   gpu-trace.log          optional GPU diagnostics
 *   gpu-trace-earlier.log   optional preceding chunk of GPU diagnostics
 *   last-session.json      how the current or most recent run went
 * The previous run's files are kept as *.prev.log / last-session.prev.json.
 */

#ifdef __cplusplus
extern "C" {
#endif

/* Choose the logs folder instead of <settings base path>/logs/. Call before
 * coppermine_log_init(). Order of precedence: this (the -logs_path
 * command-line option), then the COPPERMINE_LOGS environment variable,
 * then the default. The folder is created if needed. */
void coppermine_log_set_dir(const char *path);

/* Call first thing in main(). Rotates the old logs, routes stdout and
 * stderr into coppermine.log (still echoing to a console or pipe if one is
 * attached), installs the crash handler and marks the session as running. */
void coppermine_log_init(void);

/* Directory holding the logs. */
const char *coppermine_log_dir(void);

/* Full path of firmware.log (for the port 0xE9 capture). */
const char *coppermine_log_firmware_path(void);
/* Record the actual fallback filename or NULL if capture is disabled. */
void coppermine_log_set_firmware_name(const char *name);

#ifdef __cplusplus
}
#endif

#endif
