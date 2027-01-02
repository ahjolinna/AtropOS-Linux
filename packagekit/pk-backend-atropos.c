/*
 * PackageKit backend that stages AtropOS updates with transactional-update.
 *
 * Discover talks to PackageKit. A check is zypper dup --dry-run with the
 * options transactional-update uses, reported as one "System updates" row.
 * Update All runs transactional-update dup, which builds a new snapshot and
 * leaves the running system alone until the next reboot. While that
 * snapshot waits, a check returns no packages and asks for a reboot, and
 * the user who started the update is notified once. RestartSchedule
 * puts Discover's update page on its Restart screen. Progress during the
 * update is read from transactional-update's output (Update progress).
 *
 * Discover cannot cancel a check, so the whole check has one time limit.
 *
 * Package installs and removals are refused; applications come from
 * Flathub. Resolve answers from the RPM database and the last check, so
 * Discover can match names.
 *
 * packagekitd calls every entry point on its main thread. Anything that
 * runs a command does it in a job thread. Otherwise the daemon stops
 * answering D-Bus (progress, Cancel, other clients) until the command ends.
 *
 * Neither a check nor an update trusts a new repository signing key on
 * its own: a check runs without --gpg-auto-import-keys, and
 * atropos-performance sets ZYPPER_AUTO_IMPORT_KEYS=0 for the update.
 *
 * A failed command becomes one readable reason, with no line breaks
 * (Discover joins lines): a license, a file conflict, a setup script, a
 * full disk, a dependency, a missing download, an unreachable server, a
 * lock held by another program, a key this computer does not trust, a
 * file that failed its safety check, or the last lines of the log.
 * Repository text is shown as text, because Discover reads it as markup.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <errno.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <packagekit-glib2/packagekit.h>

/*
 * PackageKit installs no backend header. These match src/pk-backend-job.h
 * and src/pk-backend.h in PackageKit 1.4.0 and 1.4.1. A wrong one still links
 * and then crashes at run time, so check them when PackageKit changes
 * version.
 */
typedef struct _PkBackend PkBackend;
typedef struct _PkBackendJob PkBackendJob;

void pk_backend_job_finished (PkBackendJob *job);
void pk_backend_job_package (PkBackendJob *job, PkInfoEnum info, const gchar *package_id, const gchar *summary);
void pk_backend_job_details (PkBackendJob *job, const gchar *package_id, const gchar *summary, const gchar *license, PkGroupEnum group, const gchar *description, const gchar *url, gulong size, guint64 download_size);
void pk_backend_job_update_detail (PkBackendJob *job, const gchar *package_id, gchar **updates, gchar **obsoletes, gchar **vendor_urls, gchar **bugzilla_urls, gchar **cve_urls, PkRestartEnum restart, const gchar *update_text, const gchar *changelog, PkUpdateStateEnum state, const gchar *issued, const gchar *updated);
void pk_backend_job_require_restart (PkBackendJob *job, PkRestartEnum restart, const gchar *package_id);
void pk_backend_job_error_code (PkBackendJob *job, PkErrorEnum code, const gchar *details, ...) G_GNUC_PRINTF (3, 4);
void pk_backend_job_set_status (PkBackendJob *job, PkStatusEnum status);
void pk_backend_job_set_allow_cancel (PkBackendJob *job, gboolean allow_cancel);
void pk_backend_job_set_percentage (PkBackendJob *job, guint percentage);
void pk_backend_job_set_item_progress (PkBackendJob *job, const gchar *package_id, PkStatusEnum status, guint percentage);
gboolean pk_backend_job_is_cancelled (PkBackendJob *job);
void pk_backend_job_set_exit_code (PkBackendJob *job, PkExitEnum exit_enum);
PkExitEnum pk_backend_job_get_exit_code (PkBackendJob *job);
guint pk_backend_job_get_uid (PkBackendJob *job);
typedef void (*PkBackendJobThreadFunc) (PkBackendJob *job, GVariant *params, gpointer user_data);
gboolean pk_backend_job_thread_create (PkBackendJob *job, PkBackendJobThreadFunc func, gpointer user_data, GDestroyNotify destroy_func);
gboolean pk_backend_is_online (PkBackend *backend);

#define ATROPOS_CACHE_DIR "/var/cache/atropos-packagekit"
#define ATROPOS_CACHE_FILE ATROPOS_CACHE_DIR "/updates.tsv"
#define ATROPOS_SIZE_FILE ATROPOS_CACHE_DIR "/download-size"
#define ATROPOS_REBOOT_FILE "/run/reboot-needed"
/* One notification per staged update. /run is cleared on reboot. */
#define ATROPOS_NOTIFIED_FILE "/run/atropos-packagekit-notified"
#define ATROPOS_PERCENTAGE_INVALID 101
/*
 * Discover has no Cancel button while it checks, so a check that never
 * ends leaves it on "Fetching updates" until packagekitd restarts. On a
 * bad connection zypper can retry a stalled mirror for far longer than
 * this. The whole check gets this long: the network wait, the refresh and
 * the dry run together (collect_updates). The update itself has no limit.
 * run_command reads 0 as "no limit", so it must stay above 0.
 */
#define ATROPOS_CHECK_TIMEOUT_SECS (5 * 60)
G_STATIC_ASSERT (ATROPOS_CHECK_TIMEOUT_SECS > 0);
/* At login the network may not be up yet. A check waits this long for it. */
#define ATROPOS_NETWORK_WAIT_SECS 45
#ifdef ATROPOS_PK_TEST
/*
 * The test build makes the check limit and the network wait short: a
 * stalled stand-in stops after a second, and the wait runs on a shorter
 * second. The real backend keeps the values above.
 */
static guint atropos_test_check_secs = ATROPOS_CHECK_TIMEOUT_SECS;
static gint64 atropos_test_second_us = G_USEC_PER_SEC;
#undef ATROPOS_CHECK_TIMEOUT_SECS
#define ATROPOS_CHECK_TIMEOUT_SECS atropos_test_check_secs
#define ATROPOS_SECOND_US atropos_test_second_us
#else
#define ATROPOS_SECOND_US G_USEC_PER_SEC
#endif
/*
 * Free space before Update All (space_check). The update is refused only
 * when the space is clearly too little, so that a good update is never
 * refused: btrfs free space is approximate, and snapshots share data. The
 * root needs the download, plus half of zypper's installed size
 * (space-usage-installed; compression), plus ATROPOS_SPACE_MARGIN_BYTES
 * for btrfs metadata and the running system. The ESP (the vfat file
 * system at /efi, /boot or /boot/efi, the last mountinfo entry for it,
 * never autofs) needs ATROPOS_ESP_MIN_BYTES for every update: each new
 * snapshot writes boot files there. sdbootutil makes room above that
 * itself.
 */
#define ATROPOS_SPACE_MARGIN_BYTES ((guint64) 1024 * 1024 * 1024)
#define ATROPOS_ESP_MIN_BYTES ((guint64) 32 * 1024 * 1024)
/* Mounted file systems: read through atropos_path, so tests use a stand-in. */
#define ATROPOS_MOUNTINFO "/proc/self/mountinfo"
/* openSUSE's rpm uses the ndb backend. sqlite is the upstream default. */
static const gchar *const atropos_rpmdb_files[] = {
	"/usr/lib/sysimage/rpm/Packages.db",
	"/usr/lib/sysimage/rpm/rpmdb.sqlite",
	NULL,
};
/*
 * Test seam. The test build can move every fixed path below a folder of
 * stand-ins (atropos_test_root): the cache, the /run files, the cache
 * markers, the RPM database and the programs that run_command and the
 * notification start. A missing stand-in fails; nothing falls back to the
 * real path. The real backend uses every path as it is.
 *
 * The validator and %check run the test build on a real system. Without a
 * test root every fixed path is below ATROPOS_TEST_NO_ROOT, a path below a
 * device file: nothing there can be run, read, written or made, not even
 * by root. main () points both D-Bus buses there too.
 */
#ifdef ATROPOS_PK_TEST
#define ATROPOS_TEST_NO_ROOT "/dev/null/atropos-pk-test-no-root"
static gchar *atropos_test_root;

static const gchar *
atropos_path (const gchar *path)
{
	gchar *joined;
	const gchar *interned;

	if (path == NULL || path[0] != '/')
		return path;
	joined = g_build_filename (atropos_test_root != NULL ? atropos_test_root : ATROPOS_TEST_NO_ROOT,
				   path, NULL);
	interned = g_intern_string (joined);
	g_free (joined);
	return interned;
}
#else
#define atropos_path(path) (path)
#endif

/*
 * Space on the file system that holds PATH, in bytes: AVAIL as an
 * unprivileged program sees it (f_bavail * f_frsize) and TOTAL (f_blocks *
 * f_frsize), saturated at G_MAXUINT64. FALSE when statvfs fails; space_check
 * then refuses nothing. The test build never asks a real file system: it
 * answers from atropos_test_free (a list that ends with a NULL path) and
 * returns FALSE for every path not in it.
 */
#ifdef ATROPOS_PK_TEST
typedef struct {
	const gchar *path;
	guint64 avail;
	guint64 total;
} AtroposTestFree;
static const AtroposTestFree *atropos_test_free;
static guint atropos_test_free_calls;
#else
static guint64
atropos_mul_sat (guint64 a, guint64 b)
{
	return (a != 0 && b > G_MAXUINT64 / a) ? G_MAXUINT64 : a * b;
}
#endif

static gboolean
atropos_fs_space (const gchar *path, guint64 *avail, guint64 *total)
{
#ifdef ATROPOS_PK_TEST
	const AtroposTestFree *f;

	atropos_test_free_calls++;
	for (f = atropos_test_free; path != NULL && f != NULL && f->path != NULL; f++) {
		if (g_strcmp0 (f->path, path) == 0) {
			*avail = f->avail;
			*total = f->total;
			return TRUE;
		}
	}
	return FALSE;
#else
	struct statvfs st;

	if (path == NULL || statvfs (path, &st) != 0)
		return FALSE;
	*avail = atropos_mul_sat (st.f_frsize, st.f_bavail);
	*total = atropos_mul_sat (st.f_frsize, st.f_blocks);
	return TRUE;
#endif
}

/* Discover shows this single row instead of one row per RPM. */
#define ATROPOS_BUNDLE_NAME "System updates"
/* The details page's link. The license stays "unknown". */
#define ATROPOS_DETAILS_URL "https://github.com/ahjolinna/AtropOS-Linux"
/* T19's vendor sentence: it only informs. */
#define ATROPOS_VENDOR_HEAD "Now from another publisher"
#define ATROPOS_NOTIFY_APP "AtropOS"
#define ATROPOS_NOTIFY_TITLE "System updates ready"
#define ATROPOS_NOTIFY_BODY "The updates take effect when you restart the computer. You can keep working until then."
/*
 * Expire with the server default. 0 means never expire. An untyped 0 is
 * also an int, and Notify's replaces-id is a uint, so the call is rejected
 * when plasmashell has not published introspection yet.
 */
#define ATROPOS_NOTIFY_REPLACES "@u 0"
#define ATROPOS_NOTIFY_ACTIONS "@as []"
#define ATROPOS_NOTIFY_HINTS "@a{sv} {}"
#define ATROPOS_NOTIFY_EXPIRE "@i -1"

typedef struct {
	gchar *section;
	gchar *name;
	gchar *edition;
	gchar *arch;
	gchar *repo;
	gchar *summary;
} AtroposPkg;

static void
atropos_pkg_free (AtroposPkg *pkg)
{
	if (pkg == NULL)
		return;
	g_free (pkg->section);
	g_free (pkg->name);
	g_free (pkg->edition);
	g_free (pkg->arch);
	g_free (pkg->repo);
	g_free (pkg->summary);
	g_free (pkg);
}

/* The longest error text sent. Discover shows it in one dialog. */
#define ATROPOS_TEXT_MAX 1500

/*
 * Text that Discover shows. Package names, summaries and log lines come
 * from repositories and tools, and Discover reads error and details text
 * as Qt rich or styled text: "<" would start markup (a fake warning, a
 * remote image, a link), so it is shown as U+2039. Invalid UTF-8 would
 * make PackageKit drop the whole text. Control characters, line breaks
 * included, become spaces; Discover joins lines anyway. So do the bidi
 * controls, which could reorder what a key name or log line shows. MAX bytes (0: no
 * limit) cuts on a character boundary and ends with an ellipsis.
 */
static gchar *
atropos_display_text (const gchar *text, gsize max)
{
	static const gchar ellipsis[] = "\u2026";
	gchar *valid;
	GString *out;
	const gchar *p;

	if (text == NULL)
		return g_strdup ("");
	valid = g_utf8_make_valid (text, -1);
	out = g_string_sized_new (strlen (valid));
	for (p = valid; *p != '\0'; p = g_utf8_next_char (p)) {
		gunichar c = g_utf8_get_char (p);

		if (c == '<')
			g_string_append (out, "\u2039");
		else if (c < 0x20 || c == 0x7f || (c >= 0x80 && c < 0xa0) ||
			 /* bidi marks, embeddings, overrides and isolates, line and paragraph separators */
			 c == 0x061c || c == 0x200e || c == 0x200f || (c >= 0x2028 && c <= 0x202e) ||
			 (c >= 0x2066 && c <= 0x2069))
			g_string_append_c (out, ' ');
		else
			g_string_append_len (out, p, g_utf8_next_char (p) - p);
	}
	g_free (valid);
	if (max > sizeof ellipsis && out->len > max) {
		gsize keep = max - (sizeof ellipsis - 1);

		while (keep > 0 && ((guchar) out->str[keep] & 0xc0) == 0x80)
			keep--;
		g_string_truncate (out, keep);
		g_string_append (out, ellipsis);
	}
	return g_string_free (out, FALSE);
}

static gchar *
atropos_field (const gchar *text)
{
	gchar *copy;
	gchar *p;

	if (text == NULL || text[0] == '\0')
		return g_strdup ("unknown");
	copy = atropos_display_text (text, 0);
	for (p = copy; *p != '\0'; p++) {
		if (*p == ';' || *p == '\t' || *p == '\n' || *p == '\r')
			*p = ' ';
	}
	return copy;
}

static gboolean
atropos_reboot_pending (void)
{
	return g_file_test (atropos_path (ATROPOS_REBOOT_FILE), G_FILE_TEST_EXISTS);
}

static void
child_set_pgroup (gpointer unused)
{
	(void) unused;
	if (setpgid (0, 0) != 0)
		_exit (127);
}

/*
 * How long a stopped command gets between SIGTERM and SIGKILL.
 * transactional-update traps TERM and runs tukit abort, which discards
 * the new snapshot; tukit itself ignores TERM. A SIGKILL before that ends
 * can leave a half-made snapshot (not the default) until snapper cleans
 * it up, and zypper or a long setup script can take a while to stop. So
 * the update waits two minutes. A check has no snapshot to clean up.
 */
#define ATROPOS_UPDATE_KILL_SECS 120
#define ATROPOS_CHECK_KILL_SECS 10
/* How long something the command started may keep its pipes open after it exited. */
#define ATROPOS_DRAIN_SECS 5
#ifdef ATROPOS_PK_TEST
/* The tests divide these waits, so that a test of them stays short. */
static gint64 atropos_test_wait_divisor = 1;
#define ATROPOS_WAIT_US(secs) ((gint64) (secs) * G_USEC_PER_SEC / atropos_test_wait_divisor)
#else
#define ATROPOS_WAIT_US(secs) ((gint64) (secs) * G_USEC_PER_SEC)
#endif

/* The steps of transactional-update dup, in the order they run. */
typedef enum {
	ATROPOS_PHASE_PREPARE,	/* new snapshot, repositories, solving */
	ATROPOS_PHASE_DOWNLOAD,
	ATROPOS_PHASE_INSTALL,
	ATROPOS_PHASE_CLOSE,	/* zypper returned; the snapshot is being closed */
} AtroposPhase;

typedef struct {
	gchar *output;		/* stdout only. The dry-run XML is parsed from this. */
	gchar *stderr_text;	/* failure text. Not part of the XML document. */
	gint exit_code;
	gboolean cancelled;
	gboolean timed_out;	/* stopped at the check time limit */
	gchar *error;		/* spawn failure. The child never ran. */
	gboolean committed;	/* zypper is done. Only snapshot steps remain. */
	/* Update progress. Only an update sets item_id; a check reports none. */
	const gchar *item_id;	/* Discover's System updates row */
	AtroposPhase phase;
	guint overall;		/* 0-100 for the whole update. It never goes down. */
	guint expected;		/* packages to download, from zypper's summary */
	guint preloaded;	/* "Preloading: ... [done]" lines so far */
} AtroposRun;

static void
atropos_run_clear (AtroposRun *run)
{
	g_free (run->output);
	g_free (run->stderr_text);
	g_free (run->error);
	run->output = NULL;
	run->stderr_text = NULL;
	run->error = NULL;
}

/*
 * Update progress
 *
 * Discover reads a PackageKit percentage only while the status is
 * Download, where it shows half of it (0-50), or Update, where it shows
 * 50 plus half of it (50-100). Other statuses leave its bar where it was.
 * The System updates row moves only with ItemProgress for that row.
 *
 * So an update keeps one figure from 0 to 100. The row gets it as it is.
 * The job percentage is twice the figure until installing starts, and
 * twice what is past 50 after that. PackageKit accepts that drop only
 * from 101 (unknown), so installing starts by sending 101.
 *
 *     0-10   preparing: snapshot opened, zypper started, installed
 *            packages read, the upgrade computed
 *    10-50   downloading: zypper preloads packages in parallel with no
 *            count, so its [done] lines are counted against its summary,
 *            then its (n/N) Retrieving lines
 *    50-95   installing: zypper's (n/N) Installing, Removing, Cleaning up
 *    95-100  closing the snapshot and making it the default
 *
 * Preparing took 18 seconds and preloading 54 in the 2026-11-21 update.
 * Before this, both showed an empty bar.
 */
#define ATROPOS_PREPARE_END 10
#define ATROPOS_DOWNLOAD_END 50
#define ATROPOS_INSTALL_END 95

/*
 * Cancel counts: run_command stops the run, or does at its next turn.
 * PackageKit then shows its own Cancel status, so the output read
 * meanwhile changes no status and no progress. After zypper has returned,
 * Cancel is ignored (note_line) and the update goes on as before.
 */
static gboolean
run_stopping (PkBackendJob *job, const AtroposRun *run)
{
	return run->cancelled || run->timed_out ||
		(!run->committed && pk_backend_job_is_cancelled (job));
}

static void
advance (PkBackendJob *job, AtroposRun *run, guint overall)
{
	PkStatusEnum item_status;
	guint percentage;

	if (overall > 100 || overall <= run->overall || run_stopping (job, run))
		return;
	run->overall = overall;
	if (run->phase < ATROPOS_PHASE_INSTALL) {
		percentage = MIN (overall, ATROPOS_DOWNLOAD_END) * 2;
		item_status = run->phase == ATROPOS_PHASE_PREPARE ?
			PK_STATUS_ENUM_SETUP : PK_STATUS_ENUM_DOWNLOAD;
	} else {
		percentage = (MAX (overall, ATROPOS_DOWNLOAD_END) - ATROPOS_DOWNLOAD_END) * 2;
		item_status = run->phase == ATROPOS_PHASE_INSTALL ?
			PK_STATUS_ENUM_UPDATE : PK_STATUS_ENUM_COMMIT;
	}
	pk_backend_job_set_percentage (job, percentage);
	pk_backend_job_set_item_progress (job, run->item_id, item_status, overall);
}

/* While stopping the phase stays too: the next line that starts it sends it then. */
static void
enter_phase (PkBackendJob *job, AtroposRun *run, AtroposPhase phase, PkStatusEnum status)
{
	if (run_stopping (job, run))
		return;
	/* The status goes first: Discover reads it when the percentage changes. */
	pk_backend_job_set_status (job, status);
	if (phase == ATROPOS_PHASE_INSTALL && run->phase < ATROPOS_PHASE_INSTALL)
		pk_backend_job_set_percentage (job, ATROPOS_PERCENTAGE_INVALID);
	run->phase = phase;
}

/* (n/N) anywhere in the line. Installs print it as "( 12/292)". */
static gboolean
line_count (const gchar *line, guint *done, guint *total)
{
	const gchar *p;

	for (p = line; (p = strchr (p, '(')) != NULL; p++) {
		if (sscanf (p, "(%u/%u)", done, total) == 2 && *total > 0 && *done <= *total)
			return TRUE;
	}
	return FALSE;
}

/*
 * zypper's summary, e.g. "745 packages to upgrade, 14 to downgrade,
 * 25 new, 1 to remove." Upgrades, downgrades, new packages and
 * reinstalls are downloaded. Vendor and architecture changes are also
 * counted as upgrades or downgrades, and removals download nothing.
 * Returns FALSE for any other line.
 */
static gboolean
summary_downloads (const gchar *line, guint *count)
{
	gchar **parts;
	gboolean known = FALSE;
	guint sum = 0;
	guint i;

	if (!g_ascii_isdigit (line[0]) || !g_str_has_suffix (line, "."))
		return FALSE;
	parts = g_strsplit (line, ", ", -1);
	for (i = 0; parts[i] != NULL; i++) {
		guint n = 0;

		if (sscanf (parts[i], "%u", &n) != 1) {
			known = FALSE;
			break;
		}
		if (strstr (parts[i], " vendor") != NULL || strstr (parts[i], " arch") != NULL ||
		    strstr (parts[i], " source") != NULL || strstr (parts[i], " to remove") != NULL) {
			known = TRUE;
		} else if (strstr (parts[i], " to upgrade") != NULL ||
			   strstr (parts[i], " to downgrade") != NULL ||
			   strstr (parts[i], " new") != NULL ||
			   strstr (parts[i], " to reinstall") != NULL ||
			   strstr (parts[i], " to re-install") != NULL) {
			known = TRUE;
			sum += n;
		} else {
			known = FALSE;
			break;
		}
	}
	g_strfreev (parts);
	if (known)
		*count = sum;
	return known;
}

static void
note_prepare_line (PkBackendJob *job, AtroposRun *run, const gchar *line)
{
	guint expected = 0;

	if (g_str_has_prefix (line, "ID: ")) {
		advance (job, run, 3);	/* tukit made the new snapshot */
	} else if (g_str_has_prefix (line, "Executing `zypper")) {
		if (!run_stopping (job, run))
			pk_backend_job_set_status (job, PK_STATUS_ENUM_REFRESH_CACHE);
		advance (job, run, 4);
	} else if (g_str_has_prefix (line, "Reading installed packages")) {
		advance (job, run, 6);
	} else if (g_str_has_prefix (line, "Computing distribution upgrade")) {
		if (!run_stopping (job, run))
			pk_backend_job_set_status (job, PK_STATUS_ENUM_DEP_RESOLVE);
		advance (job, run, 7);
	} else if (summary_downloads (line, &expected)) {
		run->expected = expected;
		advance (job, run, 9);
	} else if (g_str_has_prefix (line, "Continue?")) {
		enter_phase (job, run, ATROPOS_PHASE_DOWNLOAD, PK_STATUS_ENUM_DOWNLOAD);
		advance (job, run, ATROPOS_PREPARE_END);
	}
}

/*
 * The steps are read from transactional-update's output, which
 * run_command keeps in the C locale. Once zypper has returned, whether
 * it installed, had nothing to do or failed, transactional-update is
 * closing or discarding the snapshot. A kill then can leave a
 * half-finished snapshot, so Cancel is turned off. In every Discover run
 * in transactional-update.log (6.1.3 and 6.2.1), the first "Application
 * returned" line is the dup's own.
 */
static void
note_line (PkBackendJob *job, AtroposRun *run, const gchar *line)
{
	const guint span = ATROPOS_DOWNLOAD_END - ATROPOS_PREPARE_END;
	gboolean install;
	gboolean download;
	guint done = 0;
	guint total = 0;

	if (run->item_id == NULL)
		return;
	if (run->phase == ATROPOS_PHASE_CLOSE) {
		if (strstr (line, "New default snapshot is") != NULL)
			advance (job, run, 100);
		return;
	}
	if (strstr (line, "Application returned with exit status") != NULL) {
		/* The row moves on only when something was installed. */
		gboolean installed = run->phase == ATROPOS_PHASE_INSTALL;

		run->committed = TRUE;
		pk_backend_job_set_allow_cancel (job, FALSE);
		enter_phase (job, run, ATROPOS_PHASE_CLOSE, PK_STATUS_ENUM_COMMIT);
		if (installed)
			advance (job, run, ATROPOS_INSTALL_END + 1);
		return;
	}

	install = strstr (line, "Installing:") != NULL || strstr (line, "Removing:") != NULL ||
		strstr (line, "Cleaning up:") != NULL;
	/* "Retrieving repository 'x' metadata" is zypper refreshing, not a download. */
	download = !install &&
		((g_str_has_prefix (line, "Retrieving") &&
		  !g_str_has_prefix (line, "Retrieving repository")) ||
		 g_str_has_prefix (line, "Preloading") || g_str_has_prefix (line, "In cache"));

	if (install) {
		if (run->phase < ATROPOS_PHASE_INSTALL)
			enter_phase (job, run, ATROPOS_PHASE_INSTALL, PK_STATUS_ENUM_UPDATE);
		if (line_count (line, &done, &total))
			advance (job, run, ATROPOS_DOWNLOAD_END +
				 (done * (ATROPOS_INSTALL_END - ATROPOS_DOWNLOAD_END)) / total);
		return;
	}
	if (!download) {
		if (run->phase == ATROPOS_PHASE_PREPARE)
			note_prepare_line (job, run, line);
		return;
	}
	if (run->phase == ATROPOS_PHASE_PREPARE) {
		enter_phase (job, run, ATROPOS_PHASE_DOWNLOAD, PK_STATUS_ENUM_DOWNLOAD);
		advance (job, run, ATROPOS_PREPARE_END);
	}
	if (run->phase != ATROPOS_PHASE_DOWNLOAD)
		return;
	if (g_str_has_prefix (line, "Preloading: ") && strstr (line, "[done]") != NULL) {
		run->preloaded++;
		if (run->expected > 0)
			advance (job, run, ATROPOS_PREPARE_END +
				 (MIN (run->preloaded, run->expected) * span) / run->expected);
	} else if (line_count (line, &done, &total)) {
		advance (job, run, ATROPOS_PREPARE_END + (done * span) / total);
	}
}

/*
 * What is kept of each command's output. A failure text needs the start
 * (a licence or solver problem comes early) and the end (the reason and
 * transactional-update's exit), not the middle of a long install, and
 * root packagekitd should not hold a log of any size. So each stream keeps
 * its first ATROPOS_OUTPUT_HEAD and its last ATROPOS_OUTPUT_TAIL bytes. A
 * cut drops the partial line at each side of what is left out and puts
 * one line there (ATROPOS_CUT_HEAD ...), which the failure text treats as
 * noise. The largest recorded update printed 311 KiB, so a real one is
 * rarely cut.
 *
 * The dry run's stdout (--xmlout) is the XML document the check parses, with
 * a description per package (911 KB for a full rebuild). It is kept whole
 * while it fits in ATROPOS_XML_MAX, the cut line included; a longer one
 * keeps only its start, so the parser rejects it (T7). Resolve's rpm -qa
 * (--queryformat) is read the same way: about 70 bytes a package, so the
 * list is whole up to about 200,000 installed packages; a cut one loses its
 * end, never its middle.
 *
 * note_output keeps at most ATROPOS_LINE_MAX bytes of one line.
 */
#define ATROPOS_OUTPUT_HEAD ((gsize) 64 * 1024)
#define ATROPOS_OUTPUT_TAIL ((gsize) 256 * 1024)
#define ATROPOS_XML_MAX ((gsize) 16 * 1024 * 1024)
#define ATROPOS_LINE_MAX ((gsize) 4096)
#define ATROPOS_CUT_HEAD "[atropos-packagekit left out "
#define ATROPOS_CUT_LINE ATROPOS_CUT_HEAD "%" G_GUINT64_FORMAT " bytes of output here]\n"
/* Room for the cut line, so that a cut dry run stays within ATROPOS_XML_MAX. */
#define ATROPOS_CUT_ROOM 128

typedef struct {
	GString *buf;
	gsize head_max;
	gsize tail_max;		/* 0: nothing after the head is kept */
	gboolean cut;
	gsize head_len;		/* after the cut: the head, which ends at a line end */
	gboolean tail_whole;	/* the byte before the kept end is a newline */
	guint64 dropped;
} AtroposStream;

static void
stream_init (AtroposStream *s, gsize head_max, gsize tail_max)
{
	memset (s, 0, sizeof *s);
	s->buf = g_string_new (NULL);
	s->head_max = head_max;
	s->tail_max = tail_max;
}

/* Leaves out LEN bytes at the start of what follows the head. */
static void
stream_drop (AtroposStream *s, gsize len)
{
	if (len == 0)
		return;
	s->tail_whole = s->buf->str[s->head_len + len - 1] == '\n';
	g_string_erase (s->buf, s->head_len, len);
	s->dropped += len;
}

static void
stream_add (AtroposStream *s, const gchar *data, gsize len)
{
	if (!s->cut && s->buf->len + len > s->head_max + s->tail_max) {
		/* The head is the first head_max bytes, so the chunk fills it first. */
		gsize fill = s->buf->len < s->head_max ? MIN (len, s->head_max - s->buf->len) : 0;
		gsize keep;

		g_string_append_len (s->buf, data, fill);
		data += fill;
		len -= fill;
		keep = MIN (s->buf->len, s->head_max);
		while (keep > 0 && s->buf->str[keep - 1] != '\n')
			keep--;
		s->cut = TRUE;
		s->head_len = keep;
		s->tail_whole = TRUE;
	}
	if (s->cut && s->tail_max == 0) {
		s->dropped += len;
		stream_drop (s, s->buf->len - s->head_len);
		return;
	}
	g_string_append_len (s->buf, data, len);
	/* Cut back once the end is twice its size, so each byte moves at most once. */
	if (s->cut && s->buf->len - s->head_len > 2 * s->tail_max)
		stream_drop (s, s->buf->len - s->head_len - s->tail_max);
}

/* The kept text. Frees the stream. */
static gchar *
stream_finish (AtroposStream *s)
{
	if (s->cut) {
		gsize tail = s->buf->len - s->head_len;
		gchar *line;

		if (tail > s->tail_max)
			stream_drop (s, tail - s->tail_max);
		if (!s->tail_whole) {
			const gchar *start = s->buf->str + s->head_len;
			const gchar *nl = memchr (start, '\n', s->buf->len - s->head_len);

			stream_drop (s, nl != NULL ? (gsize) (nl - start) + 1 : s->buf->len - s->head_len);
		}
		line = g_strdup_printf (ATROPOS_CUT_LINE, s->dropped);
		g_string_insert (s->buf, s->head_len, line);
		g_free (line);
	}
	return g_string_free (s->buf, FALSE);
}

/*
 * LINE holds one pipe's output after its last newline. Each pipe has its
 * own, so a piece of stderr never joins a half line of stdout. Only the
 * first ATROPOS_LINE_MAX bytes of a line are kept for note_line.
 */
static void
note_output (PkBackendJob *job, AtroposRun *run, GString *line, const gchar *chunk, gboolean flush)
{
	const gchar *p = chunk;

	while (p != NULL && *p != '\0') {
		const gchar *nl = strchr (p, '\n');
		gsize len = nl != NULL ? (gsize) (nl - p) : strlen (p);

		if (line->len < ATROPOS_LINE_MAX)
			g_string_append_len (line, p, MIN (len, ATROPOS_LINE_MAX - line->len));
		if (nl == NULL)
			break;
		note_line (job, run, line->str);
		g_string_truncate (line, 0);
		p = nl + 1;
	}
	if (flush && line->len > 0) {
		note_line (job, run, line->str);
		g_string_truncate (line, 0);
	}
}

/*
 * stdout and stderr stay separate buffers. A successful dry-run is XML on
 * stdout, and any stderr warning would make GMarkup reject that document.
 * zypper writes a file conflict on stderr. Failure text joins the two
 * after the command has already failed.
 */
static void
read_pipe (gint fd, AtroposStream *stream, GString *line, PkBackendJob *job, AtroposRun *run, gboolean *eof)
{
	gchar tmp[4096];
	ssize_t n;

	n = read (fd, tmp, sizeof tmp - 1);
	if (n > 0) {
		tmp[n] = '\0';
		stream_add (stream, tmp, (gsize) n);
		note_output (job, run, line, tmp, FALSE);
		return;
	}
	if (n == 0 || (n < 0 && errno != EINTR))
		*eof = TRUE;
}

/* Microseconds from SIGTERM to SIGKILL: only the update (item_id set) waits long. */
static gint64
kill_wait_us (const AtroposRun *run)
{
	return run->item_id != NULL ? ATROPOS_WAIT_US (ATROPOS_UPDATE_KILL_SECS) :
		ATROPOS_WAIT_US (ATROPOS_CHECK_KILL_SECS);
}

/*
 * timeout_secs 0 means no limit. A timeout stops the command like Cancel.
 * item_id is set only for the update: progress is then read from the
 * output and sent for that row.
 */
static gboolean
run_command (PkBackendJob *job, gchar **argv, AtroposRun *run, guint timeout_secs,
	     const gchar *item_id)
{
	GPid pid = 0;
	gint out_fd = -1;
	gint err_fd = -1;
	GError *error = NULL;
	AtroposStream out_buf;
	AtroposStream err_buf;
	/* The dry run's XML and rpm -qa (Resolve) are read whole; every other stream is a log. */
	gboolean xml = g_strv_contains ((const gchar *const *) argv, "--xmlout") ||
		g_strv_contains ((const gchar *const *) argv, "--queryformat");
	GString *out_line;
	GString *err_line;
	gboolean out_eof = FALSE;
	gboolean err_eof = FALSE;
	gboolean exited = FALSE;
	gboolean termed = FALSE;
	gint status = 0;
	gint64 term_at = 0;
	gint64 exited_at = 0;
	gint64 deadline = 0;

	memset (run, 0, sizeof *run);
	run->exit_code = -1;
	run->item_id = item_id;
	pk_backend_job_set_allow_cancel (job, TRUE);
	pk_backend_job_set_percentage (job, ATROPOS_PERCENTAGE_INVALID);

	/*
	 * zypper XML tags are stable, but the "New default snapshot" line is
	 * translated. Force C so that match, and the dry-run parse, stay stable.
	 * The child environment is a copy. packagekitd keeps its own locale.
	 */
	{
		gchar **env = g_get_environ ();

		env = g_environ_setenv (env, "LANG", "C", TRUE);
		env = g_environ_setenv (env, "LC_ALL", "C", TRUE);
		env = g_environ_setenv (env, "LC_MESSAGES", "C", TRUE);
		/*
		 * packagekitd clears its environment after exec. g_get_environ()
		 * is then empty, and bash's default PATH has no sbin, so
		 * transactional-update cannot find btrfs or tukit.
		 */
		env = g_environ_setenv (env, "PATH",
					"/usr/local/sbin:/usr/sbin:/usr/local/bin:/usr/bin:/sbin:/bin",
					TRUE);
		/* argv[0] through the test seam; the real backend runs it as it is. */
		gchar **spawn_argv = g_strdupv (argv);
		gboolean spawned;

		g_free (spawn_argv[0]);
		spawn_argv[0] = g_strdup (atropos_path (argv[0]));
#ifdef ATROPOS_PK_TEST
		/* The seam moves only full paths; a bare name would be found on PATH. */
		if (!g_path_is_absolute (spawn_argv[0])) {
			g_strfreev (spawn_argv);
			g_strfreev (env);
			run->error = g_strdup ("test build: program without a full path");
			return FALSE;
		}
#endif
		spawned = g_spawn_async_with_pipes (NULL, spawn_argv, env,
						    G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD,
						    child_set_pgroup, NULL, &pid, NULL, &out_fd, &err_fd, &error);
		g_strfreev (spawn_argv);
		if (!spawned) {
			run->error = g_strdup (error->message);
			g_error_free (error);
			g_strfreev (env);
			return FALSE;
		}
		g_strfreev (env);
	}
	if (setpgid (pid, pid) != 0 && errno != EACCES)
		g_debug ("setpgid: %s", g_strerror (errno));
	/* The row shows the update has started before the snapshot exists. */
	if (item_id != NULL)
		advance (job, run, 1);
	if (timeout_secs > 0)
		deadline = g_get_monotonic_time () + (gint64) timeout_secs * G_USEC_PER_SEC;

	if (xml)
		stream_init (&out_buf, ATROPOS_XML_MAX - ATROPOS_CUT_ROOM, 0);
	else
		stream_init (&out_buf, ATROPOS_OUTPUT_HEAD, ATROPOS_OUTPUT_TAIL);
	stream_init (&err_buf, ATROPOS_OUTPUT_HEAD, ATROPOS_OUTPUT_TAIL);
	out_line = g_string_new (NULL);
	err_line = g_string_new (NULL);
	while (!out_eof || !err_eof || !exited) {
		struct pollfd pfd[2] = { { 0 } };
		gint npfd = 0;
		gint out_slot = -1;
		gint err_slot = -1;

		/*
		 * Count time, not loop turns. A streaming zypper fills a pipe
		 * many times a second, and SIGKILL that soon skips
		 * transactional-update's snapshot cleanup and can leave a
		 * zypp lock. kill_wait_us lets the process group exit cleanly.
		 */
		if (!run->committed && !run->timed_out && pk_backend_job_is_cancelled (job))
			run->cancelled = TRUE;
		if (!run->cancelled && !run->timed_out && deadline != 0 &&
		    g_get_monotonic_time () >= deadline)
			run->timed_out = TRUE;
		if (run->cancelled || run->timed_out) {
			if (!termed) {
				kill (-pid, SIGTERM);
				termed = TRUE;
				term_at = g_get_monotonic_time ();
			} else if (g_get_monotonic_time () - term_at >= kill_wait_us (run)) {
				kill (-pid, SIGKILL);
			}
		}

		if (!out_eof) {
			pfd[npfd].fd = out_fd;
			pfd[npfd].events = POLLIN;
			pfd[npfd].revents = 0;
			out_slot = npfd++;
		}
		if (!err_eof) {
			pfd[npfd].fd = err_fd;
			pfd[npfd].events = POLLIN;
			pfd[npfd].revents = 0;
			err_slot = npfd++;
		}
		/*
		 * npfd == 0 still has to wait. Otherwise a child that closed
		 * both pipes and has not exited makes this loop spin.
		 */
		if (poll (npfd > 0 ? pfd : NULL, npfd, 200) > 0) {
			if (out_slot >= 0 && (pfd[out_slot].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
				read_pipe (out_fd, &out_buf, out_line, job, run, &out_eof);
			if (err_slot >= 0 && (pfd[err_slot].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
				read_pipe (err_fd, &err_buf, err_line, job, run, &err_eof);
		}

		if (!exited) {
			pid_t got = waitpid (pid, &status, WNOHANG);
			if (got == pid) {
				exited = TRUE;
				exited_at = g_get_monotonic_time ();
				if (WIFEXITED (status))
					run->exit_code = WEXITSTATUS (status);
				else if (WIFSIGNALED (status))
					run->exit_code = 128 + WTERMSIG (status);
			} else if (got < 0 && errno == ECHILD) {
				exited = TRUE;
				exited_at = g_get_monotonic_time ();
			}
		}

		if ((run->cancelled || run->timed_out) && exited)
			break;
		/*
		 * Something the command started can keep the pipe open after
		 * the command itself has exited. Waiting for EOF then never
		 * ends and the job hangs. ATROPOS_DRAIN_SECS is enough to drain it.
		 * The loop ends only after the command has exited.
		 */
		if (exited && g_get_monotonic_time () - exited_at >= ATROPOS_WAIT_US (ATROPOS_DRAIN_SECS))
			break;
	}
	/* A last line without a newline still counts. */
	note_output (job, run, out_line, NULL, TRUE);
	note_output (job, run, err_line, NULL, TRUE);
	g_string_free (out_line, TRUE);
	g_string_free (err_line, TRUE);

	if (out_fd >= 0)
		close (out_fd);
	if (err_fd >= 0)
		close (err_fd);
	g_spawn_close_pid (pid);
	run->output = stream_finish (&out_buf);
	run->stderr_text = stream_finish (&err_buf);
	/*
	 * 102 and 103 are zypper's "finished, reboot or restart suggested"
	 * codes. The command did its work. 106 (a repository was skipped)
	 * stays a failure so Discover does not treat a partial refresh as done.
	 */
	return !run->cancelled && !run->timed_out &&
		(run->exit_code == 0 || run->exit_code == 102 || run->exit_code == 103);
}

static const gchar *
attr_value (const gchar **names, const gchar **values, const gchar *key)
{
	guint i;

	if (names == NULL)
		return NULL;
	for (i = 0; names[i] != NULL; i++) {
		if (g_strcmp0 (names[i], key) == 0)
			return values[i];
	}
	return NULL;
}

/*
 * T19's vendor sentence: the packages that come from another vendor after
 * the dup. zypper's XML names no vendor, so the sentence names packages.
 * They are a separate list: the row's count, its id and Resolve read only
 * the package sections.
 */
#define ATROPOS_VENDOR_FILE ATROPOS_CACHE_DIR "/vendor-changes"
#define ATROPOS_VENDOR_NAMES_MAX 10
#define ATROPOS_VENDOR_NAME_MAX 64

typedef struct {
	gchar *section;
	GPtrArray *pkgs;
	gboolean in_error;
	GString *error_text;
	guint64 download_size;
	guint64 installed_size;	/* space-usage-installed, for space_check */
	gboolean in_vendor;	/* inside <to-change-vendor> */
	GPtrArray *vendors;	/* its package names */
} ParseState;

/*
 * zypper's space-usage-installed in bytes. It is signed in zypper's XML
 * like space-usage-diff, so a value below 0, or one that is not a number,
 * is 0.
 */
static guint64
installed_size_value (const gchar *text)
{
	gchar *end = NULL;
	gint64 value;

	if (text == NULL)
		return 0;
	value = g_ascii_strtoll (text, &end, 10);
	if (end == text || *end != '\0' || value < 0)
		return 0;
	return (guint64) value;
}

/*
 * Adds a vendor-change name as T19 shows it: as text like every name, at
 * most ATROPOS_VENDOR_NAME_MAX bytes, each name once.
 */
static void
vendors_add (GPtrArray *vendors, const gchar *raw)
{
	gchar *field;
	gchar *name;

	if (raw == NULL || raw[0] == '\0')
		return;
	field = atropos_field (raw);
	name = atropos_display_text (field, ATROPOS_VENDOR_NAME_MAX);
	g_free (field);
	for (guint i = 0; i < vendors->len; i++) {
		if (g_strcmp0 (g_ptr_array_index (vendors, i), name) == 0) {
			g_free (name);
			return;
		}
	}
	g_ptr_array_add (vendors, name);
}

static void
parse_start (GMarkupParseContext *context, const gchar *name, const gchar **names, const gchar **values, gpointer user, GError **error)
{
	ParseState *state = user;
	const gchar *type;
	AtroposPkg *pkg;

	(void) context;
	(void) error;
	if (g_strcmp0 (name, "to-upgrade") == 0 || g_strcmp0 (name, "to-downgrade") == 0 ||
	    g_strcmp0 (name, "to-install") == 0 || g_strcmp0 (name, "to-reinstall") == 0 ||
	    g_strcmp0 (name, "to-remove") == 0) {
		g_free (state->section);
		state->section = g_strdup (name + 3);
		return;
	}
	/* Its packages are also in to-upgrade, to-downgrade or to-reinstall. */
	if (g_strcmp0 (name, "to-change-vendor") == 0) {
		state->in_vendor = TRUE;
		return;
	}
	if (g_strcmp0 (name, "message") == 0 && g_strcmp0 (attr_value (names, values, "type"), "error") == 0) {
		state->in_error = TRUE;
		return;
	}
	/*
	 * Zypper puts the whole download on install-summary, not on each
	 * solvable. Slowroll does not publish per-package or delta sizes.
	 */
	if (g_strcmp0 (name, "install-summary") == 0) {
		const gchar *download = attr_value (names, values, "download-size");

		if (download != NULL && download[0] != '\0')
			state->download_size = g_ascii_strtoull (download, NULL, 10);
		state->installed_size = installed_size_value (attr_value (names, values, "space-usage-installed"));
		return;
	}
	if (g_strcmp0 (name, "solvable") != 0)
		return;
	type = attr_value (names, values, "type");
	if (type != NULL && g_strcmp0 (type, "package") != 0)
		return;
	if (state->in_vendor) {
		vendors_add (state->vendors, attr_value (names, values, "name"));
		return;
	}
	if (state->section == NULL)
		return;
	pkg = g_new0 (AtroposPkg, 1);
	pkg->section = g_strdup (state->section);
	pkg->name = atropos_field (attr_value (names, values, "name"));
	pkg->edition = atropos_field (attr_value (names, values, "edition"));
	pkg->arch = atropos_field (attr_value (names, values, "arch"));
	pkg->repo = atropos_field (attr_value (names, values, "repository"));
	pkg->summary = atropos_field (attr_value (names, values, "summary"));
	g_ptr_array_add (state->pkgs, pkg);
}

static void
parse_end (GMarkupParseContext *context, const gchar *name, gpointer user, GError **error)
{
	ParseState *state = user;

	(void) context;
	(void) error;
	if (g_str_has_prefix (name, "to-") && state->section != NULL &&
	    g_strcmp0 (name + 3, state->section) == 0) {
		g_clear_pointer (&state->section, g_free);
	}
	if (g_strcmp0 (name, "to-change-vendor") == 0)
		state->in_vendor = FALSE;
	if (g_strcmp0 (name, "message") == 0)
		state->in_error = FALSE;
}

static void
parse_text (GMarkupParseContext *context, const gchar *text, gsize len, gpointer user, GError **error)
{
	ParseState *state = user;

	(void) context;
	(void) error;
	if (state->in_error)
		g_string_append_len (state->error_text, text, len);
}

/*
 * The dry run's packages, its download size, and for space_check and T19
 * its installed size and the vendor-change names (INSTALLED_SIZE and
 * VENDORS_OUT may be NULL).
 */
static GPtrArray *
parse_dry_run (const gchar *xml, gchar **error_text, guint64 *download_size, guint64 *installed_size,
	       GPtrArray **vendors_out)
{
	GMarkupParser vtable = {
		parse_start,
		parse_end,
		parse_text,
		NULL,
		NULL,
	};
	ParseState state;
	GMarkupParseContext *context;
	GError *error = NULL;
	gboolean ok;

	state.section = NULL;
	state.pkgs = g_ptr_array_new_with_free_func ((GDestroyNotify) atropos_pkg_free);
	state.in_error = FALSE;
	state.error_text = g_string_new (NULL);
	state.download_size = 0;
	state.installed_size = 0;
	state.in_vendor = FALSE;
	state.vendors = g_ptr_array_new_with_free_func (g_free);
	context = g_markup_parse_context_new (&vtable, 0, &state, NULL);
	ok = g_markup_parse_context_parse (context, xml, -1, &error) &&
	     g_markup_parse_context_end_parse (context, &error);
	g_markup_parse_context_free (context);
	g_free (state.section);
	if (!ok) {
		if (download_size != NULL)
			*download_size = 0;
		if (installed_size != NULL)
			*installed_size = 0;
		if (vendors_out != NULL)
			*vendors_out = NULL;
		if (error_text != NULL)
			*error_text = g_strdup (error->message);
		g_error_free (error);
		g_ptr_array_free (state.pkgs, TRUE);
		g_ptr_array_free (state.vendors, TRUE);
		g_string_free (state.error_text, TRUE);
		return NULL;
	}
	if (download_size != NULL)
		*download_size = state.download_size;
	if (installed_size != NULL)
		*installed_size = state.installed_size;
	if (vendors_out != NULL)
		*vendors_out = state.vendors;
	else
		g_ptr_array_free (state.vendors, TRUE);
	if (error_text != NULL) {
		/* g_strstrip leaves the GString's len: test the first byte. */
		g_strstrip (state.error_text->str);
		if (state.error_text->str[0] != '\0' && state.pkgs->len == 0)
			*error_text = g_string_free (state.error_text, FALSE);
		else
			*error_text = NULL;
	}
	if (error_text == NULL || *error_text == NULL)
		g_string_free (state.error_text, TRUE);
	return state.pkgs;
}

#ifdef ATROPOS_PK_TEST
/* The old interface: the tests and the old main () block parse with it. */
static GPtrArray *
parse_zypper_xml (const gchar *xml, gchar **error_text, guint64 *download_size)
{
	return parse_dry_run (xml, error_text, download_size, NULL, NULL);
}
#endif

static gboolean
write_cache (GPtrArray *pkgs)
{
	GString *text;
	guint i;
	gboolean ok;

	if (g_mkdir_with_parents (atropos_path (ATROPOS_CACHE_DIR), 0755) != 0)
		return FALSE;
	text = g_string_new (NULL);
	for (i = 0; i < pkgs->len; i++) {
		AtroposPkg *pkg = g_ptr_array_index (pkgs, i);
		g_string_append_printf (text, "%s\t%s\t%s\t%s\t%s\t%s\n",
					pkg->section, pkg->name, pkg->edition,
					pkg->arch, pkg->repo, pkg->summary);
	}
	/* Writes a temporary file and renames it over the old one. */
	ok = g_file_set_contents (atropos_path (ATROPOS_CACHE_FILE), text->str, text->len, NULL);
	g_string_free (text, TRUE);
	return ok;
}

/*
 * The download size, and on the second line the installed size for
 * space_check. A forced refresh deletes the file, so both go together. A
 * file of the version before has one line: the installed size is then 0.
 */
static gboolean
write_download_size (guint64 download_size, guint64 installed_size)
{
	gchar *text;
	gboolean ok;

	if (g_mkdir_with_parents (atropos_path (ATROPOS_CACHE_DIR), 0755) != 0)
		return FALSE;
	text = g_strdup_printf ("%" G_GUINT64_FORMAT "\n%" G_GUINT64_FORMAT "\n", download_size, installed_size);
	ok = g_file_set_contents (atropos_path (ATROPOS_SIZE_FILE), text, -1, NULL);
	g_free (text);
	return ok;
}

static guint64
read_download_size (void)
{
	gchar *text = NULL;
	guint64 download_size = 0;

	if (!g_file_get_contents (atropos_path (ATROPOS_SIZE_FILE), &text, NULL, NULL))
		return 0;
	download_size = g_ascii_strtoull (text, NULL, 10);
	g_free (text);
	return download_size;
}

static guint64
read_installed_size (void)
{
	gchar *text = NULL;
	gchar **lines;
	guint64 installed_size;

	if (!g_file_get_contents (atropos_path (ATROPOS_SIZE_FILE), &text, NULL, NULL))
		return 0;
	lines = g_strsplit (text, "\n", 3);
	g_free (text);
	installed_size = lines[0] != NULL ? installed_size_value (lines[1]) : 0;
	g_strfreev (lines);
	return installed_size;
}

/*
 * The vendor-change names, one per line (atropos_field leaves no line
 * break in a name). No vendor change: no file, so an old list never shows.
 */
static gboolean
write_vendors (GPtrArray *vendors)
{
	GString *text;
	gboolean ok;

	if (vendors == NULL || vendors->len == 0)
		return g_unlink (atropos_path (ATROPOS_VENDOR_FILE)) == 0 || errno == ENOENT;
	if (g_mkdir_with_parents (atropos_path (ATROPOS_CACHE_DIR), 0755) != 0)
		return FALSE;
	text = g_string_new (NULL);
	for (guint i = 0; i < vendors->len; i++)
		g_string_append_printf (text, "%s\n", (const gchar *) g_ptr_array_index (vendors, i));
	ok = g_file_set_contents (atropos_path (ATROPOS_VENDOR_FILE), text->str, text->len, NULL);
	g_string_free (text, TRUE);
	return ok;
}

/* The names as written, checked again as T19 shows them. Never NULL. */
static GPtrArray *
read_vendors (void)
{
	GPtrArray *vendors = g_ptr_array_new_with_free_func (g_free);
	gchar *text = NULL;
	gchar **lines;

	if (!g_file_get_contents (atropos_path (ATROPOS_VENDOR_FILE), &text, NULL, NULL))
		return vendors;
	lines = g_strsplit (text, "\n", -1);
	g_free (text);
	for (guint i = 0; lines[i] != NULL; i++)
		vendors_add (vendors, lines[i]);
	g_strfreev (lines);
	return vendors;
}

static GPtrArray *
read_cache (void)
{
	gchar *text = NULL;
	gchar **lines;
	guint i;
	GPtrArray *pkgs;

	if (!g_file_get_contents (atropos_path (ATROPOS_CACHE_FILE), &text, NULL, NULL))
		return NULL;
	pkgs = g_ptr_array_new_with_free_func ((GDestroyNotify) atropos_pkg_free);
	lines = g_strsplit (text, "\n", -1);
	g_free (text);
	for (i = 0; lines[i] != NULL; i++) {
		gchar **fields;
		AtroposPkg *pkg;

		if (lines[i][0] == '\0')
			continue;
		fields = g_strsplit (lines[i], "\t", 6);
		if (g_strv_length (fields) < 6) {
			g_strfreev (fields);
			continue;
		}
		pkg = g_new0 (AtroposPkg, 1);
		pkg->section = fields[0];
		pkg->name = fields[1];
		pkg->edition = fields[2];
		pkg->arch = fields[3];
		pkg->repo = fields[4];
		pkg->summary = fields[5];
		g_free (fields);
		g_ptr_array_add (pkgs, pkg);
	}
	g_strfreev (lines);
	return pkgs;
}

/*
 * A newer mtime means zypper or transactional-update ran outside Discover,
 * or the repositories changed. A refresh replaces the folders in
 * /var/cache/zypp/raw (the folder above them keeps its date); adding or
 * removing a repository or a service changes /etc/zypp/repos.d or
 * /etc/zypp/services.d, and editing one changes its file (the folder keeps
 * its date); a package lock changes /etc/zypp/locks; zypper's own state is
 * in /var/lib/zypp; every transactional-update run writes its log.
 * transactional-update 6.2 keeps its state file in /run, so the old one in
 * /var/lib/misc is no marker. /run/reboot-needed is handled before this
 * cache is consulted.
 */
static const gchar *const atropos_cache_markers[] = {
	"/var/cache/zypp/raw",
	"/etc/zypp/repos.d",
	"/etc/zypp/services.d",
	"/etc/zypp/locks",
	"/var/lib/zypp",
	"/var/log/transactional-update.log",
	NULL,
};
/* Markers whose files are markers too. */
static const gchar *const atropos_cache_marker_dirs[] = {
	"/etc/zypp/repos.d",
	"/etc/zypp/services.d",
	NULL,
};

/* Whether a file in DIR (a real path) is newer than CACHED. */
static gboolean
marker_dir_is_newer (const gchar *dir, gint64 cached)
{
	const gchar *full = atropos_path (dir);
	GDir *folder = g_dir_open (full, 0, NULL);
	const gchar *name;
	gboolean newer = FALSE;

	if (folder == NULL)
		return FALSE;
	while (!newer && (name = g_dir_read_name (folder)) != NULL) {
		gchar *path = g_build_filename (full, name, NULL);
		GStatBuf st;

		newer = g_stat (path, &st) == 0 && (gint64) st.st_mtime > cached;
		g_free (path);
	}
	g_dir_close (folder);
	return newer;
}

static gboolean
cache_is_fresh (guint max_age)
{
	GStatBuf st;
	gint64 cached;
	gint64 age;
	guint i;

	if (max_age == 0 || g_stat (atropos_path (ATROPOS_CACHE_FILE), &st) != 0)
		return FALSE;
	cached = (gint64) st.st_mtime;
	/* A file dated in the future (the clock went back) is stale too. */
	age = (g_get_real_time () / G_USEC_PER_SEC) - cached;
	if (age < 0 || age >= (gint64) max_age)
		return FALSE;
	for (i = 0; atropos_cache_markers[i] != NULL; i++) {
		GStatBuf marker;

		if (g_stat (atropos_path (atropos_cache_markers[i]), &marker) == 0 &&
		    (gint64) marker.st_mtime > cached)
			return FALSE;
	}
	for (i = 0; atropos_cache_marker_dirs[i] != NULL; i++) {
		if (marker_dir_is_newer (atropos_cache_marker_dirs[i], cached))
			return FALSE;
	}
	return TRUE;
}

/* "784 packages" (and "1 package"). */
static gchar *
bundle_count_text (guint count)
{
	if (count == 1)
		return g_strdup ("1 package");
	return g_strdup_printf ("%u packages", count);
}

/*
 * The row's package-id. Discover shows its version as the row's second
 * line, so the version is the package count. GetUpdates sends this id,
 * Discover sends it back in UpdatePackages, and update_thread falls back
 * to bundle_package_id () without one: all of them count the cached list,
 * so they agree. Everything else (get_details, resolve) matches the row
 * by its name only. Without a list the version stays "pending".
 */
static gchar *
bundle_package_id_for (guint count)
{
	gchar *version;
	gchar *package_id;

	if (count == 0)
		return pk_package_id_build (ATROPOS_BUNDLE_NAME, "pending", "noarch", "slowroll");
	version = bundle_count_text (count);
	package_id = pk_package_id_build (ATROPOS_BUNDLE_NAME, version, "noarch", "slowroll");
	g_free (version);
	return package_id;
}

static gchar *
bundle_package_id (void)
{
	GPtrArray *pkgs = read_cache ();
	gchar *package_id = bundle_package_id_for (pkgs != NULL ? pkgs->len : 0);

	if (pkgs != NULL)
		g_ptr_array_free (pkgs, TRUE);
	return package_id;
}

static gchar *
bundle_summary (guint count, guint64 download_size)
{
	gchar *count_text = bundle_count_text (count);
	gchar *summary;

	if (download_size > 0) {
		gchar *size_text = g_format_size_full (download_size, G_FORMAT_SIZE_IEC_UNITS);

		summary = g_strdup_printf ("%s, %s to download. They take effect after the next restart.",
					   count_text, size_text);
		g_free (size_text);
	} else {
		summary = g_strdup_printf ("%s. They take effect after the next restart.", count_text);
	}
	g_free (count_text);
	return summary;
}

/*
 * One Discover row for the whole dup. The cache still lists every RPM so
 * resolve can answer "is this name in the update?".
 */
static void
emit_system_updates (PkBackendJob *job, GPtrArray *pkgs, guint64 download_size)
{
	gchar *package_id;
	gchar *summary;

	if (pkgs == NULL || pkgs->len == 0)
		return;
	summary = bundle_summary (pkgs->len, download_size);
	package_id = bundle_package_id_for (pkgs->len);
	pk_backend_job_package (job, PK_INFO_ENUM_NORMAL, package_id, summary);
	g_free (summary);
	g_free (package_id);
}

/*
 * Failure text
 *
 * A failed command's output is split once into stripped, non-empty lines
 * with a lower-case copy of each. The checks below read that. run_command
 * forces the C locale, so zypper's wording is stable enough to match.
 *
 * Discover reads the text as rich text, so a line break would be lost:
 * no text has one. Each text is one paragraph: what happened and that
 * nothing was changed (LEAD_UPDATE or LEAD_CHECK), what to do, and last
 * "Details: " with at most ATROPOS_ITEMS_MAX items joined by " • ", each
 * at most ATROPOS_ITEM_MAX bytes. Names inside one item are joined by
 * ", " and end "and N more". fail_job caps the whole text at
 * ATROPOS_TEXT_MAX, so compose() stops adding items before that.
 */
typedef struct {
	GPtrArray *lines;
	GPtrArray *lower;
} AtroposLog;

#define LOG_LINE(log, i) ((const gchar *) g_ptr_array_index ((log)->lines, (i)))
#define LOG_LOWER(log, i) ((const gchar *) g_ptr_array_index ((log)->lower, (i)))

/* run->item_id is set only for the update, so it picks the lead. */
#define LEAD_UPDATE "The update was not installed, and nothing on this computer was changed."
#define LEAD_CHECK "Could not check for updates. Nothing was changed."
#define ATROPOS_ITEMS_MAX 5
#define ATROPOS_ITEM_MAX 300
#define ATROPOS_NAMES_MAX 3
#define ATROPOS_BULLET " \u2022 "
/* Kept free for " • and N more files." */
#define ATROPOS_TAIL_ROOM 40

#define BODY_MISSING "Some files of this update are not on the update server yet. " \
	"This happens while new updates are being published. Try again in an hour or two."
#define BODY_LICENSE "A package in this update has a license that must be accepted first, " \
	"and Discover cannot ask you. To accept it, open Konsole, run " \
	"sudo transactional-update --interactive dup, answer yes to the license, " \
	"then restart the computer."
#define BODY_CONFLICT "Two packages in this update contain the same file. This is a fault " \
	"in the update, not on your computer, so trying again will fail until a fixed " \
	"update is published. Check again in a day or two."
#define BODY_SCRIPT "A package failed while it was being set up. Try again later. " \
	"If it fails again, report it to AtropOS."
#define BODY_DISK "The disk is full. Free some space, for example by emptying the Trash " \
	"or removing apps you no longer use, then try again."
#define BODY_DEP "A package in the update needs another package that is not available. " \
	"This usually fixes itself within a day while updates are being published, so " \
	"try again later. If it lasts more than two days, report it to AtropOS."
#define BODY_ORPHAN "Some installed packages are no longer offered by any update server, " \
	"so the update cannot replace them. Report it to AtropOS."
#define BODY_OTHER "The updater stopped with an error. Try again later. If it happens " \
	"again, copy this text and report it to AtropOS."
#define BODY_NOISE "The updater stopped without giving a reason. Try again later. " \
	"If it happens again, report it to AtropOS."
#define BODY_LOCK "Another program is installing or updating software right now. " \
	"Wait until it has finished, then try again."
#define BODY_KEY "An update server sent data signed with a key this computer does not " \
	"trust. Try again later, if possible on another network. If it keeps happening, " \
	"report it to AtropOS."
#define BODY_BAD_FILE "A file from an update server failed its safety check, so it was not " \
	"used. This is a fault on the server or the network, not on your computer. Try again " \
	"later, if possible on another network. If it keeps happening, report it to AtropOS."
#define BODY_SPAWN "The updater could not be started. Try again later. If it happens " \
	"again, report it to AtropOS."
/*
 * T24, sizes in T18's format. BODY_SPACE: SHORT. SPACE_DETAILS:
 * NEED, FREE. ESP_DETAILS: ATROPOS_ESP_MIN_BYTES, the ESP's FREE. The
 * Details items are joined with ATROPOS_BULLET, and the last ends with ".".
 */
#define BODY_SPACE "There is not enough free space on the disk for this update. Free up at " \
	"least %s, for example by emptying the Trash, deleting large files you no " \
	"longer need or removing apps you no longer use, then try again."
#define BODY_SPACE_BOOT "The small part of the disk that the computer starts from is too full for " \
	"the new start-up files in this update. Emptying the Trash or removing " \
	"apps does not free space there. Copy this text and report it to AtropOS."
#define SPACE_DETAILS "the update needs about %s, and the disk has %s free"
#define ESP_DETAILS "the EFI system partition needs %s free and has %s free"
#define TEXT_CANCELLED "Stopped before it finished. Nothing was changed."

/*
 * zypper's transaction summary: "The following 823 packages are going to
 * be upgraded:" and the lines of names under it. It says what the update
 * would have done, never why it failed, and one list can fill Details.
 * The lists of what failed ("failed to install", "were skipped") stay.
 */
static gboolean
line_is_summary_head (const gchar *line)
{
	return g_str_has_prefix (line, "The following ") && g_str_has_suffix (line, ":") &&
		(strstr (line, " going to ") != NULL ||
		 strstr (line, " will not be installed") != NULL ||
		 strstr (line, " will NOT be installed") != NULL ||
		 strstr (line, " automatically selected") != NULL ||
		 strstr (line, " locked and will not be changed") != NULL ||
		 strstr (line, "support") != NULL ||
		 strstr (line, "system reboot:") != NULL);
}

/* A line of names under a summary head: "glibc libxkbcommon0 mozilla-nspr". */
static gboolean
line_is_name_list (const gchar *line)
{
	const gchar *p;

	for (p = line; *p != '\0'; p++) {
		if (!g_ascii_isalnum (*p) && strchr (" ._+-", *p) == NULL)
			return FALSE;
	}
	return line[0] != '\0' && !g_str_has_suffix (line, ".");
}

/* zypper's vendor and architecture lists: "foo  x86_64 -> noarch", "obs://... -> openSUSE". */
static gboolean
line_is_change_list (const gchar *line)
{
	return strstr (line, " -> ") != NULL && !g_str_has_suffix (line, ".");
}

/* zypper groups some lists: " Available:" and " Installed:" under the lock head. */
static gboolean
line_is_summary_group (const gchar *line)
{
	const gchar *p = line;

	while (g_ascii_isalpha (*p))
		p++;
	return p > line && p[0] == ':' && p[1] == '\0';
}

static AtroposLog *
log_parse (const gchar *text)
{
	AtroposLog *log = g_new0 (AtroposLog, 1);
	gchar **parts;
	gboolean in_summary = FALSE;
	guint i;

	log->lines = g_ptr_array_new_with_free_func (g_free);
	log->lower = g_ptr_array_new_with_free_func (g_free);
	if (text == NULL)
		return log;
	parts = g_strsplit (text, "\n", -1);
	for (i = 0; parts[i] != NULL; i++) {
		const gchar *line = g_strstrip (parts[i]);

		if (line[0] == '\0') {
			in_summary = FALSE;
			continue;
		}
		/* The summary ends at a blank line or at the first line that is not names. */
		if (in_summary && (line_is_name_list (line) || line_is_summary_group (line) ||
				   line_is_change_list (line)))
			continue;
		in_summary = line_is_summary_head (line);
		if (in_summary)
			continue;
		g_ptr_array_add (log->lines, g_strdup (line));
		g_ptr_array_add (log->lower, g_ascii_strdown (line, -1));
	}
	g_strfreev (parts);
	return log;
}

static void
log_free (AtroposLog *log)
{
	if (log == NULL)
		return;
	g_ptr_array_free (log->lines, TRUE);
	g_ptr_array_free (log->lower, TRUE);
	g_free (log);
}

/* needle is lower case and must fall within one line. */
static gboolean
log_has (const AtroposLog *log, const gchar *needle)
{
	guint i;

	for (i = 0; i < log->lower->len; i++) {
		if (strstr (LOG_LOWER (log, i), needle) != NULL)
			return TRUE;
	}
	return FALSE;
}

static gboolean
text_is_blank (const gchar *text)
{
	if (text == NULL)
		return TRUE;
	while (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\r')
		text++;
	return *text == '\0';
}

/*
 * Discover shows Transaction error: "" for an empty string. Never send one.
 * A command that printed nothing gets this, with its exit code if known.
 */
static gchar *
atropos_error_text (const gchar *text, gint exit_code)
{
	if (!text_is_blank (text))
		return g_strdup (text);
	if (exit_code < 0)
		return g_strdup ("The updater stopped with no output. Nothing was changed. "
				 "Try again later. If it happens again, report it to AtropOS.");
	return g_strdup_printf ("The updater stopped with no output (code %d). Nothing was "
				"changed. Try again later. If it happens again, report it to "
				"AtropOS.", exit_code);
}

/* "( 1/4) Installing: ...", "(  0/824) Executing pretrans script for: ...". */
static gboolean
line_is_step (const gchar *line)
{
	const gchar *p = line;

	if (*p++ != '(')
		return FALSE;
	while (*p == ' ')
		p++;
	if (!g_ascii_isdigit (*p))
		return FALSE;
	while (g_ascii_isdigit (*p))
		p++;
	if (*p++ != '/' || !g_ascii_isdigit (*p))
		return FALSE;
	while (g_ascii_isdigit (*p))
		p++;
	return *p == ')';
}

/* zypper's progress marks: "[..done]" at the end, a run of dots, "attention]". */
static gboolean
line_is_progress_mark (const gchar *line)
{
	const gchar *rest = line + strspn (line, ".");

	return rest[0] == '\0' ||
		g_str_has_suffix (line, "done]") ||
		strcmp (rest, "attention]") == 0 ||
		strcmp (rest, "error]") == 0;
}

/* "3 packages to upgrade, 1 new." or "1 new package to install." */
static gboolean
line_is_summary_count (const gchar *line)
{
	static const gchar *const kinds[] = {
		"package ", "packages ", "patch ", "patches ", "pattern ", "patterns ",
		"product ", "products ", NULL,
	};
	static const gchar *const acts[] = {
		"to upgrade", "to downgrade", "to install", "to reinstall", "to remove", "to change", NULL,
	};
	const gchar *p = line;
	guint k;

	if (!g_ascii_isdigit (*p) || !g_str_has_suffix (line, "."))
		return FALSE;
	while (g_ascii_isdigit (*p))
		p++;
	if (*p++ != ' ')
		return FALSE;
	if (g_str_has_prefix (p, "new "))
		p += strlen ("new ");
	for (k = 0; kinds[k] != NULL && !g_str_has_prefix (p, kinds[k]); k++)
		;
	if (kinds[k] == NULL)
		return FALSE;
	p += strlen (kinds[k]);
	for (k = 0; acts[k] != NULL; k++) {
		if (g_str_has_prefix (p, acts[k]))
			return TRUE;
	}
	return FALSE;
}

/* "expected 0a1b..." or "but got  0a1b...": PREFIX, spaces, at least 32 hex digits. */
static gboolean
line_is_checksum (const gchar *line, const gchar *prefix)
{
	const gchar *p;

	if (!g_str_has_prefix (line, prefix))
		return FALSE;
	p = line + strlen (prefix);
	while (*p == ' ')
		p++;
	if (strlen (p) < 32)
		return FALSE;
	for (; *p != '\0'; p++) {
		if (!g_ascii_isxdigit (*p))
			return FALSE;
	}
	return TRUE;
}

/*
 * zypper 1.14.103's checksum prompt (askUserToAcceptWrongDigest) after its
 * first line, "Digest verification failed for file 'NAME'", which T23
 * shows: the file's full path in brackets, both checksums, the warning and
 * how to unblock the file. "Unblock or discard?" is a wrapper.
 */
static gboolean
line_is_digest_prompt (const gchar *line)
{
	return (line[0] == '[' && line[1] == '/' && g_str_has_suffix (line, "]") && strchr (line, ' ') == NULL) ||
		line_is_checksum (line, "expected ") ||
		line_is_checksum (line, "but got ") ||
		g_str_has_prefix (line, "Accepting packages with wrong checksums") ||
		g_str_has_prefix (line, "However if you made certain that the file with checksum") ||
		g_str_has_prefix (line, "and should be used within this operation") ||
		g_str_has_prefix (line, "to unblock using this file on your own risk");
}

/* Download and install progress, the snapshot steps and zypper's preamble. */
static gboolean
failure_line_is_noise (const gchar *line)
{
	return line_is_step (line) ||
		/* where run_command left out the middle of a long output */
		g_str_has_prefix (line, ATROPOS_CUT_HEAD) ||
		line_is_digest_prompt (line) ||
		line_is_summary_count (line) ||
		/* after the reboot list, and atropos-nvidia's autoAgreeWithLicenses */
		g_str_has_prefix (line, "Note: System reboot required") ||
		(g_str_has_prefix (line, "Automatically agreeing with ") &&
		 g_str_has_suffix (line, " license.")) ||
		line_is_progress_mark (line) ||
		g_str_has_prefix (line, "In cache") ||
		g_str_has_prefix (line, "Retrieving:") ||
		g_str_has_prefix (line, "Preloading") ||
		g_str_has_prefix (line, "Verifying") ||
		g_str_has_prefix (line, "Preparing") ||
		g_str_has_prefix (line, "Options:") ||
		g_str_has_prefix (line, "Backend:") ||
		g_str_has_prefix (line, "Continue?") ||
		g_str_has_prefix (line, "SELinux: Relabeled") ||
		(g_str_has_prefix (line, "diff: ") && strstr (line, "/etc/products.d") != NULL) ||
		/* zypper's size summary and t-u's list of files hidden by /boot or /var */
		g_str_has_prefix (line, "Package install size change") ||
		g_str_has_prefix (line, "Package download size") ||
		strstr (line, "required by packages that will be installed") != NULL ||
		strstr (line, "released by packages that will be removed") != NULL ||
		g_str_has_prefix (line, "Warning: The following files were changed in the snapshot") ||
		g_str_has_prefix (line, "other mounts and will not be visible") ||
		(g_str_has_prefix (line, "/.snapshots/") && strchr (line, ' ') == NULL) ||
		strstr (line, "Found plugin") != NULL ||
		strstr (line, "tukit ") != NULL ||
		strstr (line, "Transaction completed") != NULL ||
		strstr (line, "transactional-update finished") != NULL ||
		strstr (line, "Use '--interactive'") != NULL ||
		strstr (line, "Removing snapshot") != NULL ||
		strstr (line, "Discarding snapshot") != NULL ||
		strstr (line, "Using 'snapper'") != NULL ||
		g_str_has_prefix (line, "transactional-update ") ||
		g_str_has_prefix (line, "Separate /var detected") ||
		g_str_has_prefix (line, "Using snapshot ") ||
		g_str_has_prefix (line, "ID: ") ||
		g_str_has_prefix (line, "Calling zypper") ||
		g_str_has_prefix (line, "Executing `zypper") ||
		g_str_has_prefix (line, "Refreshing service") ||
		g_str_has_prefix (line, "Loading repository data") ||
		g_str_has_prefix (line, "Reading installed packages") ||
		g_str_has_prefix (line, "Computing distribution upgrade") ||
		g_str_has_prefix (line, "Warning: You are about to do a distribution upgrade");
}

/* Noise, solver menus and exit summaries. Never the reason. */
static gboolean
failure_line_is_wrapper (const gchar *line)
{
	return failure_line_is_noise (line) ||
		g_str_has_prefix (line, "Application returned") ||
		g_str_has_prefix (line, "Please see the above") ||
		g_str_has_prefix (line, "Problem occurred") ||
		g_str_has_prefix (line, "Executing the transaction") ||
		g_str_has_prefix (line, "Checking for ") ||
		g_str_has_prefix (line, "Solution ") ||
		g_str_has_prefix (line, "Choose from") ||
		g_str_has_prefix (line, "Choose the") ||
		g_str_has_prefix (line, "Abort, retry, ignore?") ||
		g_str_has_prefix (line, "Unblock or discard?");
}

static GPtrArray *
rows_new (void)
{
	return g_ptr_array_new_with_free_func (g_free);
}

static gboolean
rows_have (GPtrArray *rows, const gchar *row)
{
	guint i;

	for (i = 0; i < rows->len; i++) {
		if (g_strcmp0 (g_ptr_array_index (rows, i), row) == 0)
			return TRUE;
	}
	return FALSE;
}

/* Adds row unless an equal one is there. Takes ownership. */
static void
rows_add (GPtrArray *rows, gchar *row)
{
	if (row == NULL)
		return;
	if (rows_have (rows, row)) {
		g_free (row);
		return;
	}
	g_ptr_array_add (rows, row);
}

/* One Details item as Discover shows it ("<" as "‹"), at most ATROPOS_ITEM_MAX bytes. */
static gchar *
item_new (const gchar *text)
{
	return atropos_display_text (text, ATROPOS_ITEM_MAX);
}

/* "files" for 2 or more, "file" for 1. */
static const gchar *
more_word (guint n, const gchar *plural, gchar **owned)
{
	gsize len = strlen (plural);

	*owned = NULL;
	if (n != 1 || len < 2 || plural[len - 1] != 's')
		return plural;
	*owned = g_strndup (plural, len - 1);
	return *owned;
}

/* "a", "a and b", "a, b and c", "a, b, c and 4 more WHAT". */
static gchar *
names_join (GPtrArray *names, const gchar *what)
{
	GString *out = g_string_new (NULL);
	guint shown = MIN (names->len, ATROPOS_NAMES_MAX);
	guint i;

	for (i = 0; i < shown; i++) {
		if (i > 0)
			g_string_append (out, i == shown - 1 && shown == names->len ? " and " : ", ");
		g_string_append (out, g_ptr_array_index (names, i));
	}
	if (names->len > shown) {
		gchar *owned;
		const gchar *word = more_word (names->len - shown, what, &owned);

		g_string_append_printf (out, " and %u more%s%s", names->len - shown,
					word[0] != '\0' ? " " : "", word);
		g_free (owned);
	}
	return g_string_free (out, FALSE);
}

/*
 * LEAD BODY, then " Details: " and the items joined by " • ", then END.
 * At most ATROPOS_ITEMS_MAX items, and no more than fit in
 * ATROPOS_TEXT_MAX; the rest are counted in "and N more WHAT". Items are
 * already display text (item_new). Frees items.
 */
static gchar *
compose (const gchar *lead, const gchar *body, GPtrArray *items, const gchar *what, const gchar *end)
{
	GString *msg = g_string_new (lead);
	guint shown = 0;

	g_string_append_c (msg, ' ');
	g_string_append (msg, body);
	if (items != NULL && items->len > 0) {
		g_string_append (msg, " Details: ");
		while (shown < items->len && shown < ATROPOS_ITEMS_MAX) {
			const gchar *item = g_ptr_array_index (items, shown);
			gsize add = strlen (item) + (shown > 0 ? strlen (ATROPOS_BULLET) : 0);
			gsize room = (shown + 1 < items->len ? ATROPOS_TAIL_ROOM : 0) + strlen (end);

			if (shown > 0 && msg->len + add + room > ATROPOS_TEXT_MAX)
				break;
			if (shown > 0)
				g_string_append (msg, ATROPOS_BULLET);
			g_string_append (msg, item);
			shown++;
		}
		if (shown < items->len) {
			gchar *owned;
			const gchar *word = more_word (items->len - shown, what, &owned);

			g_string_append_printf (msg, "%sand %u more%s%s", ATROPOS_BULLET,
						items->len - shown, word[0] != '\0' ? " " : "", word);
			g_free (owned);
		}
		g_string_append (msg, end);
	}
	if (items != NULL)
		g_ptr_array_free (items, TRUE);
	return g_string_free (msg, FALSE);
}

/*
 * transactional-update exits 1 for every zypper failure. zypper's own
 * code is in "failed with exit code N", or else "exit status N". The last
 * one that is not 0 counts: an earlier zypper call can have returned 0.
 */
static gint
embedded_command_exit (const AtroposLog *log, gint fallback)
{
	static const gchar *const needles[] = { "failed with exit code ", "exit status ", NULL };
	guint n;

	for (n = 0; needles[n] != NULL; n++) {
		guint i = log->lines->len;

		while (i-- > 0) {
			const gchar *hit = strstr (LOG_LINE (log, i), needles[n]);
			gint code;

			if (hit == NULL)
				continue;
			hit += strlen (needles[n]);
			code = g_ascii_isdigit (*hit) ? (gint) g_ascii_strtoll (hit, NULL, 10) : 0;
			if (code > 0)
				return code;
		}
	}
	return fallback;
}

/*
 * A package file that gave up: curl's "error: 404", "404 Not Found" or
 * zypp's "not found on medium" for an .rpm. "trying next mirror" is only
 * a retry. A bare 404 is not enough: zypper counts "(404/823)", and
 * versions such as 20260404 contain it.
 */
static gboolean
line_is_hard_404 (const gchar *lower)
{
	return (strstr (lower, "error: 404") != NULL || strstr (lower, "404 not found") != NULL ||
		strstr (lower, "not found on medium") != NULL) &&
		strstr (lower, ".rpm") != NULL &&
		strstr (lower, "trying next mirror") == NULL;
}

static gboolean
has_hard_404 (const AtroposLog *log)
{
	guint i;

	for (i = 0; i < log->lower->len; i++) {
		if (line_is_hard_404 (LOG_LOWER (log, i)))
			return TRUE;
	}
	return FALSE;
}

/*
 * transactional-update dup never passes --auto-agree-with-licenses, so a
 * package with a EULA (everything on download.nvidia.com) is refused.
 * autoAgreeWithLicenses in zypper.conf is the only switch it honours.
 */
static gboolean
has_license_abort (const AtroposLog *log)
{
	return log_has (log, "aborting installation due to the need for license confirmation") ||
		log_has (log, "use the --auto-agree-with-licenses option");
}

/*
 * Another package manager holds the lock: transactional-update's own
 * lock, or libzypp's (zypper then exits 7). Not zypper's "The following
 * item is locked", which is a package lock the person set.
 */
static gboolean
line_is_lock (const gchar *lower)
{
	return strstr (lower, "couldn't get lock") != NULL ||
		strstr (lower, "system management is locked") != NULL ||
		strstr (lower, "cannot get zypp lock") != NULL ||
		strstr (lower, "gave up waiting for the zypp lock") != NULL;
}

static gboolean
has_lock (const AtroposLog *log)
{
	guint i;

	for (i = 0; i < log->lower->len; i++) {
		if (line_is_lock (LOG_LOWER (log, i)))
			return TRUE;
	}
	return FALSE;
}

/*
 * Any other signature failure (T11), after has_new_key () and
 * has_bad_file (): libzypp 17.38's "Signature verification failed
 * [3-Signature is OK, but key is not trusted]", the one result of its
 * package check (RpmDb.cc) that line_is_bad_file does not take, and any
 * result added later. Not "Accepting file ... signed with an unknown key",
 * which is only printed with --no-gpg-checks.
 */
static gboolean
has_signature_failure (const AtroposLog *log)
{
	return log_has (log, "signature verification failed");
}

/*
 * A key this computer does not have (zypper 1.14.103 and libzypp 17.38,
 * plain and --xmlout): the key question, which --non-interactive answers
 * with reject; an unknown key; rpm's NOKEY.
 */
static gboolean
has_new_key (const AtroposLog *log)
{
	return log_has (log, "new repository or package signing key received") ||
		log_has (log, "is signed with an unknown key") ||
		log_has (log, "public key is not available");
}

/*
 * A file that failed its own check with no key question (T23): unsigned,
 * a bad signature, or a checksum that does not match. libzypp 17.38.19:
 * "Digest verification failed for file '%1%'", "Package header is not
 * signed!", "File '%1%' from repository '%2%' is unsigned.", and the
 * package check's results "[1-Unknown type of signature]", "[2-Signature
 * does not verify]", "[5-File does not exist or signature can't be
 * checked]" and "[6-File is unsigned]"; "Signature verification failed
 * for file '%1%' from repository '%2%'."; zypper 1.14.103: "Package %s
 * seems to be corrupted during transfer."; rpm 4.20 while installing:
 * "package %s does not verify: %s" (a payload digest, with pkg_gpgcheck
 * off). The key's results 3 and 4 are T11.
 */
static gboolean
line_is_bad_file (const gchar *lower)
{
	return strstr (lower, "digest verification failed") != NULL ||
		strstr (lower, "corrupted during transfer") != NULL ||
		strstr (lower, "is not signed") != NULL ||
		strstr (lower, "is unsigned") != NULL ||
		strstr (lower, "signature does not verify") != NULL ||
		strstr (lower, "unknown type of signature") != NULL ||
		strstr (lower, "signature can't be checked") != NULL ||
		strstr (lower, " does not verify: ") != NULL ||
		/* a known key, a signature that does not match the file */
		strstr (lower, "signature verification failed for file") != NULL;
}

static gboolean
has_bad_file (const AtroposLog *log)
{
	guint i;

	for (i = 0; i < log->lower->len; i++) {
		if (line_is_bad_file (LOG_LOWER (log, i)))
			return TRUE;
	}
	return FALSE;
}

/* A checksum, not a signature: the file was damaged or replaced on the way. */
static gboolean
has_bad_checksum (const AtroposLog *log)
{
	return log_has (log, "digest verification failed") || log_has (log, "corrupted during transfer");
}

/* rpm: "file PATH from install of NEW conflicts with file from package OLD" */
static gboolean
split_file_conflict (const gchar *line, gchar **path_out, gchar **newer_out, gchar **older_out)
{
	const gchar *from;
	const gchar *mid;
	const gchar *path;
	const gchar *newer;
	const gchar *older;
	gsize path_len;
	gsize newer_len;

	if (!g_str_has_prefix (line, "file "))
		return FALSE;
	path = line + 5;
	from = strstr (path, " from install of ");
	mid = from != NULL ? strstr (from + strlen (" from install of "), " conflicts with file from package ") : NULL;
	if (from == NULL || mid == NULL)
		return FALSE;
	path_len = (gsize) (from - path);
	newer = from + strlen (" from install of ");
	newer_len = (gsize) (mid - newer);
	older = mid + strlen (" conflicts with file from package ");
	if (path_len == 0 || newer_len == 0 || older[0] == '\0')
		return FALSE;
	if (path_out != NULL)
		*path_out = g_strstrip (g_strndup (path, path_len));
	if (newer_out != NULL)
		*newer_out = g_strstrip (g_strndup (newer, newer_len));
	if (older_out != NULL)
		*older_out = g_strstrip (g_strdup (older));
	return TRUE;
}

/* zypper's own progress line "Checking for file conflicts:" is not one. */
static gboolean
has_file_conflict (const AtroposLog *log)
{
	guint i;

	for (i = 0; i < log->lines->len; i++) {
		const gchar *lower = LOG_LOWER (log, i);

		if (split_file_conflict (LOG_LINE (log, i), NULL, NULL, NULL))
			return TRUE;
		if (failure_line_is_wrapper (LOG_LINE (log, i)))
			continue;
		if (strstr (lower, "file conflict") != NULL ||
		    strstr (lower, "conflicts between attempted") != NULL)
			return TRUE;
	}
	return FALSE;
}

/* rpm: "needs 245MB more space on the / filesystem", or inodes. */
static gboolean
has_disk_full (const AtroposLog *log)
{
	return log_has (log, "no space left") || log_has (log, "not enough space") ||
		log_has (log, "more space on the") || log_has (log, "more inodes on the");
}

static gboolean
line_is_dep_problem (const gchar *lower)
{
	return (g_str_has_prefix (lower, "problem:") && !g_str_has_prefix (lower, "problem occurred")) ||
		strstr (lower, "nothing provides") != NULL ||
		strstr (lower, "requirement cannot be provided") != NULL ||
		strstr (lower, "conflicting requests") != NULL ||
		strstr (lower, "not installable providers") != NULL ||
		strstr (lower, "unresolved") != NULL;
}

static gboolean
has_dep_problem (const AtroposLog *log)
{
	guint i;

	for (i = 0; i < log->lines->len; i++) {
		if (!failure_line_is_wrapper (LOG_LINE (log, i)) && line_is_dep_problem (LOG_LOWER (log, i)))
			return TRUE;
	}
	return FALSE;
}

/* One reason per failure, most specific first. The text and the code follow it. */
typedef enum {
	REASON_OTHER,		/* the last lines, or nothing but noise */
	REASON_LOCK,
	REASON_KEY,
	REASON_BAD_FILE,
	REASON_MISSING,
	REASON_LICENSE,
	REASON_CONFLICT,
	REASON_SCRIPT,
	REASON_DISK,
	REASON_DEP,
} AtroposReason;

static AtroposReason
log_reason (const AtroposLog *log, gint exit_code)
{
	gint reported = embedded_command_exit (log, exit_code);

	/*
	 * A missing key first, then a file that failed its own check, then any
	 * other signature failure, and only then the lock: the key question
	 * prints the key's name, which the server chose. A real lock stops
	 * zypper before it reads any repository.
	 */
	if (has_new_key (log))
		return REASON_KEY;
	if (has_bad_file (log))
		return REASON_BAD_FILE;
	if (has_signature_failure (log))
		return REASON_KEY;
	if (reported == 7 || has_lock (log)) /* ZYPPER_EXIT_ZYPP_LOCKED */
		return REASON_LOCK;
	if (has_hard_404 (log))
		return REASON_MISSING;
	if (has_license_abort (log))
		return REASON_LICENSE;
	if (has_file_conflict (log))
		return REASON_CONFLICT;
	if (reported == 107 || log_has (log, "scriptlet failed")) /* ZYPPER_EXIT_INF_RPM_SCRIPT_FAILED */
		return REASON_SCRIPT;
	if (has_disk_full (log))
		return REASON_DISK;
	if (has_dep_problem (log))
		return REASON_DEP;
	return REASON_OTHER;
}

/*
 * Exit codes below 100 are errors. Code 4 is zypper's generic failure,
 * so the text decides between a dead mirror, a lock, a conflict and the
 * rest. PackageKit's lock error is CANNOT_GET_LOCK. This is the code a
 * check sends; the update changes three of them (update_error_code).
 */
static PkErrorEnum
log_error_code (const AtroposLog *log, gint exit_code)
{
	gint reported;

	if (exit_code < 0)
		return PK_ERROR_ENUM_FAILED_INITIALIZATION;
	switch (log_reason (log, exit_code)) {
	case REASON_LOCK:
		return PK_ERROR_ENUM_CANNOT_GET_LOCK;
	case REASON_KEY:
		return PK_ERROR_ENUM_GPG_FAILURE;
	case REASON_BAD_FILE:
		return has_bad_checksum (log) ? PK_ERROR_ENUM_PACKAGE_CORRUPT : PK_ERROR_ENUM_GPG_FAILURE;
	case REASON_MISSING:
		return PK_ERROR_ENUM_PACKAGE_DOWNLOAD_FAILED;
	case REASON_LICENSE:
		return PK_ERROR_ENUM_NO_LICENSE_AGREEMENT;
	case REASON_CONFLICT:
		return PK_ERROR_ENUM_PACKAGE_CONFLICTS;
	case REASON_SCRIPT:
		return PK_ERROR_ENUM_PACKAGE_FAILED_TO_CONFIGURE;
	case REASON_DISK:
		return PK_ERROR_ENUM_NO_SPACE_ON_DEVICE;
	case REASON_DEP:
		return PK_ERROR_ENUM_DEP_RESOLUTION_FAILED;
	case REASON_OTHER:
	default:
		break;
	}

	reported = embedded_command_exit (log, exit_code);
	switch (reported) {
	case 5: /* ZYPPER_EXIT_ERR_PRIVILEGES */
		return PK_ERROR_ENUM_NOT_AUTHORIZED;
	case 6: /* ZYPPER_EXIT_NO_REPOS */
		return PK_ERROR_ENUM_REPO_CONFIGURATION_ERROR;
	case 105: /* ZYPPER_EXIT_ON_SIGNAL */
		return PK_ERROR_ENUM_TRANSACTION_CANCELLED;
	case 106: /* ZYPPER_EXIT_INF_REPOS_SKIPPED */
		return PK_ERROR_ENUM_REPO_NOT_AVAILABLE;
	default:
		break;
	}
	if (log_has (log, "please insert"))
		return PK_ERROR_ENUM_MEDIA_CHANGE_REQUIRED;
	if (log_has (log, "no network") || log_has (log, "network is unreachable"))
		return PK_ERROR_ENUM_NO_NETWORK;
	if (log_has (log, "valid metadata not found") ||
	    log_has (log, "not found on medium") ||
	    log_has (log, "couldn't resolve host") ||
	    log_has (log, "could not resolve") ||
	    log_has (log, "name or service not known") ||
	    log_has (log, "connection refused") ||
	    log_has (log, "connection timed out") ||
	    log_has (log, "timeout exceeded") ||
	    log_has (log, "no more mirrors"))
		return PK_ERROR_ENUM_REPO_NOT_AVAILABLE;
	if (log_has (log, "conflict"))
		return PK_ERROR_ENUM_PACKAGE_CONFLICTS;
	if (log_has (log, "unresolved") || log_has (log, "solver"))
		return PK_ERROR_ENUM_DEP_RESOLUTION_FAILED;
	if (reported == 8) /* ZYPPER_EXIT_ERR_COMMIT */
		return PK_ERROR_ENUM_TRANSACTION_ERROR;
	if (reported == 1 || reported == 2 || reported == 3)
		return PK_ERROR_ENUM_INTERNAL_ERROR;
	if (reported > 128)
		return PK_ERROR_ENUM_PROCESS_KILL;
	return PK_ERROR_ENUM_TRANSACTION_ERROR;
}

/*
 * Discover's PackageKitUpdater::errorFound drops these three during
 * Update All and shows nothing at all. A check shows every code. A real
 * Cancel is sent before this (fail_command), so any other "cancelled" is
 * zypper stopped by a signal from elsewhere.
 */
static PkErrorEnum
update_error_code (PkErrorEnum code)
{
	switch (code) {
	case PK_ERROR_ENUM_NO_LICENSE_AGREEMENT:
		return PK_ERROR_ENUM_PACKAGE_INSTALL_BLOCKED;
	case PK_ERROR_ENUM_NOT_AUTHORIZED:
	case PK_ERROR_ENUM_TRANSACTION_CANCELLED:
		return PK_ERROR_ENUM_TRANSACTION_ERROR;
	default:
		return code;
	}
}

/* The rpm file name on a download line, without the directory. */
static gchar *
rpm_basename_in (const gchar *line)
{
	const gchar *hit;
	const gchar *start;

	hit = strstr (line, ".rpm");
	if (hit == NULL)
		return NULL;
	start = hit;
	while (start > line && start[-1] != ' ' && start[-1] != '/' &&
	       start[-1] != '\'' && start[-1] != '"')
		start--;
	return g_strndup (start, (gsize) (hit - start) + 4);
}

/* T1: packages listed in the repository but not downloadable yet. */
static gchar *
missing_download_text (const AtroposLog *log, const gchar *lead)
{
	GPtrArray *names = rows_new ();
	GPtrArray *items = rows_new ();
	guint i;

	for (i = 0; i < log->lines->len; i++) {
		if (line_is_hard_404 (LOG_LOWER (log, i)))
			rows_add (names, rpm_basename_in (LOG_LINE (log, i)));
	}
	if (names->len > 0) {
		gchar *list = names_join (names, "");
		gchar *item = g_strconcat ("not on the server yet: ", list, NULL);

		g_ptr_array_add (items, item_new (item));
		g_free (item);
		g_free (list);
	}
	g_ptr_array_free (names, TRUE);
	return compose (lead, BODY_MISSING, items, "", ".");
}

/* T3: "PATH is in both A and B" for each conflicting file. */
static gchar *
file_conflict_text (const AtroposLog *log, const gchar *lead)
{
	GPtrArray *items = rows_new ();
	guint i;

	for (i = 0; i < log->lines->len; i++) {
		gchar *path = NULL;
		gchar *newer = NULL;
		gchar *older = NULL;
		gchar *row;

		if (!split_file_conflict (LOG_LINE (log, i), &path, &newer, &older))
			continue;
		row = g_strdup_printf ("%s is in both %s and %s", path, newer, older);
		rows_add (items, item_new (row));
		g_free (row);
		g_free (path);
		g_free (newer);
		g_free (older);
	}
	return compose (lead, BODY_CONFLICT, items, "files", ".");
}

/* T4: rpm's "%post(NAME) scriptlet failed, exit status 1". */
static gchar *
scriptlet_failure_text (const AtroposLog *log, const gchar *lead)
{
	GPtrArray *names = rows_new ();
	GPtrArray *items = rows_new ();
	guint i;

	for (i = 0; i < log->lines->len; i++) {
		const gchar *line = LOG_LINE (log, i);
		const gchar *open;
		const gchar *close;
		gchar *name;

		if (strstr (LOG_LOWER (log, i), "scriptlet failed") == NULL)
			continue;
		open = strchr (line, '(');
		close = open != NULL ? strchr (open + 1, ')') : NULL;
		if (open == NULL || close == NULL)
			continue;
		name = g_strstrip (g_strndup (open + 1, (gsize) (close - open - 1)));
		if (name[0] == '\0')
			g_free (name);
		else
			rows_add (names, name);
	}
	if (names->len > 0) {
		gchar *list = names_join (names, "packages");
		gchar *item = g_strconcat ("setup failed for ", list, NULL);

		g_ptr_array_add (items, item_new (item));
		g_free (item);
		g_free (list);
	}
	g_ptr_array_free (names, TRUE);
	return compose (lead, BODY_SCRIPT, items, "", ".");
}

/* Replaces every from in text. */
static gchar *
replace_all (const gchar *text, const gchar *from, const gchar *to)
{
	gchar **parts = g_strsplit (text, from, -1);
	gchar *joined = g_strjoinv (to, parts);

	g_strfreev (parts);
	return joined;
}

/* libzypp names a package "the to be installed X" or "the installed X". */
static const gchar *
skip_owner (const gchar *text)
{
	if (g_str_has_prefix (text, "the to be installed "))
		return text + strlen ("the to be installed ");
	if (g_str_has_prefix (text, "the installed "))
		return text + strlen ("the installed ");
	return text;
}

/* Version relations in words. A check's dialog would read "<" as markup. */
static gchar *
relations_in_words (const gchar *text)
{
	static const gchar *const words[][2] = {
		{ " <= ", " up to " }, { " >= ", " at least " },
		{ " < ", " older than " }, { " > ", " newer than " },
	};
	gchar *out = g_strdup (text);
	guint i;

	for (i = 0; i < G_N_ELEMENTS (words); i++) {
		gchar *next = replace_all (out, words[i][0], words[i][1]);

		g_free (out);
		out = next;
	}
	return out;
}

/* A capability from zypper: spaces and one pair of quotes off, relations in words. */
static gchar *
capability_text (const gchar *start, gsize len)
{
	gchar *raw = g_strstrip (g_strndup (start, len));
	gchar *out;
	gsize n;

	if (raw == NULL)
		return g_strdup ("");
	n = strlen (raw);

	if (n > 0 && raw[n - 1] == ',')
		raw[--n] = '\0';
	if (n >= 2 && raw[0] == '\'' && raw[n - 1] == '\'') {
		raw[n - 1] = '\0';
		out = relations_in_words (raw + 1);
	} else {
		out = relations_in_words (raw);
	}
	g_free (raw);
	return out;
}

/* "nvidia-gl-G07-620.85.02-1.1.x86_64" -> "nvidia-gl-G07". Anything else stays. */
static gchar *
solvable_name (const gchar *solvable)
{
	static const gchar *const archs[] = {
		"x86_64", "noarch", "i586", "i686", "aarch64", "armv7hl",
		"ppc64le", "s390x", "riscv64", NULL,
	};
	gchar *text = g_strstrip (g_strdup (solvable));
	gchar *dot = strrchr (text, '.');
	gchar *base;
	guint n;

	if (dot == NULL || !g_strv_contains (archs, dot + 1))
		return text;
	base = g_strndup (text, (gsize) (dot - text));
	for (n = 0; n < 2; n++) {
		gchar *dash = strrchr (base, '-');

		if (dash == NULL || dash == base) {
			g_free (base);
			return text;
		}
		*dash = '\0';
	}
	g_free (text);
	return base;
}

/* What one dependency row says, before rows are grouped. */
typedef enum {
	DEP_PLAIN,		/* a row as zypper gave it, cleaned */
	DEP_NOTHING,		/* nothing provides CAP needed by PKG */
	DEP_UNMET,		/* PKG requires CAP, but this requirement cannot be provided */
	DEP_ORPHAN,		/* PKG is installed, and no dup repository has it */
	DEP_INSTALLED,		/* "problem with the installed PKG": an orphan if the log says so */
} AtroposDepKind;

typedef struct {
	AtroposDepKind kind;
	gchar *what;		/* the capability, or the row of DEP_PLAIN */
	GPtrArray *names;	/* package names, no version or arch */
} AtroposDep;

static void
atropos_dep_free (gpointer data)
{
	AtroposDep *dep = data;

	g_free (dep->what);
	g_ptr_array_free (dep->names, TRUE);
	g_free (dep);
}

/* Adds PKG to the row of this kind and capability, or a new row. */
static void
deps_add (GPtrArray *deps, AtroposDepKind kind, gchar *what, const gchar *pkg)
{
	AtroposDep *dep = NULL;
	guint i;

	for (i = 0; i < deps->len && dep == NULL; i++) {
		AtroposDep *have = g_ptr_array_index (deps, i);

		if (have->kind == kind && g_strcmp0 (have->what, what) == 0)
			dep = have;
	}
	if (dep == NULL) {
		dep = g_new0 (AtroposDep, 1);
		dep->kind = kind;
		dep->what = what;
		dep->names = rows_new ();
		g_ptr_array_add (deps, dep);
	} else {
		g_free (what);
	}
	if (pkg != NULL)
		rows_add (dep->names, solvable_name (pkg));
}

/* NAME already has a row that names what it needs. */
static gboolean
deps_need (GPtrArray *deps, const gchar *name)
{
	guint i;

	for (i = 0; i < deps->len; i++) {
		AtroposDep *dep = g_ptr_array_index (deps, i);

		if ((dep->kind == DEP_NOTHING || dep->kind == DEP_UNMET) && rows_have (dep->names, name))
			return TRUE;
	}
	return FALSE;
}

/*
 * One line of zypper's solver output into deps. "Problem: 1: ..." rows,
 * their "- ..." details and bare "nothing provides" lines count; the
 * number, "Detailed information:" and the solutions do not. Returns TRUE
 * when the line names an installed package that no dup repository has.
 */
static gboolean
dep_parse_line (GPtrArray *deps, const gchar *line)
{
	const gchar *body = line;
	gboolean detail = FALSE;
	const gchar *hit;
	const gchar *but;

	if (g_str_has_prefix (body, "Problem:") && !g_str_has_prefix (body, "Problem occurred")) {
		body += strlen ("Problem:");
		while (*body == ' ')
			body++;
		if (g_ascii_isdigit (*body)) {
			const gchar *p = body;

			while (g_ascii_isdigit (*p))
				p++;
			if (p[0] == ':' && p[1] == ' ')
				body = p + 2;
		}
	} else if (g_str_has_prefix (body, "- ")) {
		body += 2;
		detail = TRUE;
	} else if ((hit = strstr (body, "nothing provides ")) != NULL) {
		body = hit;
	} else if (strstr (body, "conflicting requests") == NULL) {
		return FALSE;
	}
	if (g_str_has_prefix (body, "Detailed information"))
		return FALSE;

	/*
	 * The needles share their spaces: in "nothing provides needed by X"
	 * " needed by " starts inside "nothing provides ". Each part must come
	 * after the one before it, or the length would be negative.
	 */
	if (g_str_has_prefix (body, "nothing provides ") && (hit = strstr (body, " needed by ")) != NULL &&
	    hit >= body + strlen ("nothing provides ")) {
		const gchar *cap = body + strlen ("nothing provides ");

		deps_add (deps, DEP_NOTHING, capability_text (cap, (gsize) (hit - cap)),
			  skip_owner (hit + strlen (" needed by ")));
		return FALSE;
	}
	if ((hit = strstr (body, " requires ")) != NULL && hit >= skip_owner (body) &&
	    (but = strstr (hit, " but this requirement cannot be provided")) != NULL &&
	    but >= hit + strlen (" requires ")) {
		const gchar *pkg = skip_owner (body);
		gchar *name = g_strndup (pkg, (gsize) (hit - pkg));
		const gchar *cap = hit + strlen (" requires ");

		deps_add (deps, DEP_UNMET, capability_text (cap, (gsize) (but - cap)), name);
		g_free (name);
		return FALSE;
	}
	if ((hit = strstr (body, " does not belong to a distupgrade repository")) != NULL &&
	    hit >= skip_owner (body)) {
		const gchar *pkg = skip_owner (body);
		gchar *name = g_strndup (pkg, (gsize) (hit - pkg));

		deps_add (deps, DEP_ORPHAN, g_strdup (""), name);
		g_free (name);
		return TRUE;
	}
	if (g_str_has_prefix (body, "problem with the installed ")) {
		deps_add (deps, DEP_INSTALLED, g_strdup (""), body + strlen ("problem with the installed "));
		return FALSE;
	}
	if (detail)
		return strstr (body, "must be replaced") != NULL;
	if (strcmp (body, "conflicting requests") == 0) {
		deps_add (deps, DEP_PLAIN, g_strdup ("the requested packages conflict with each other"), NULL);
	} else {
		gchar *step = replace_all (body, "the to be installed ", "");
		gchar *next = replace_all (step, "the installed ", "");

		deps_add (deps, DEP_PLAIN, relations_in_words (next), NULL);
		g_free (step);
		g_free (next);
	}
	return FALSE;
}

/*
 * T6. Rows that share a missing capability are one item. "problem with
 * the installed X" has its cause only in zypper's details, and zypper
 * shows the details of the first problem only: when they say "does not
 * belong to a distupgrade repository", every such row is taken as that.
 */
static gchar *
dep_problem_text (const AtroposLog *log, const gchar *lead)
{
	GPtrArray *deps = g_ptr_array_new_with_free_func (atropos_dep_free);
	GPtrArray *orphans = rows_new ();
	GPtrArray *items = rows_new ();
	gboolean orphan_cause = FALSE;
	gboolean all_orphans = TRUE;
	guint i;

	for (i = 0; i < log->lines->len; i++) {
		if (!failure_line_is_wrapper (LOG_LINE (log, i)) && dep_parse_line (deps, LOG_LINE (log, i)))
			orphan_cause = TRUE;
	}
	/* Orphans in the order zypper named them, each once. */
	for (i = 0; i < deps->len; i++) {
		AtroposDep *dep = g_ptr_array_index (deps, i);

		if (dep->kind == DEP_ORPHAN || (dep->kind == DEP_INSTALLED && orphan_cause)) {
			for (guint k = 0; k < dep->names->len; k++) {
				const gchar *name = g_ptr_array_index (dep->names, k);

				if (!deps_need (deps, name))
					rows_add (orphans, g_strdup (name));
			}
		}
	}
	for (i = 0; i < deps->len; i++) {
		AtroposDep *dep = g_ptr_array_index (deps, i);
		const gchar *first = dep->names->len > 0 ? g_ptr_array_index (dep->names, 0) : "";
		gchar *row = NULL;

		switch (dep->kind) {
		case DEP_NOTHING:
		case DEP_UNMET: {
			const gchar *why = dep->kind == DEP_NOTHING ?
				"which no update server provides" : "which is not available";

			if (dep->names->len == 1) {
				row = g_strdup_printf ("%s needs %s, %s", first, dep->what, why);
			} else {
				gchar *list = names_join (dep->names, "");

				row = g_strdup_printf ("%u packages need %s, %s: %s",
						       dep->names->len, dep->what, why, list);
				g_free (list);
			}
			all_orphans = FALSE;
			break;
		}
		case DEP_INSTALLED:
			for (guint k = 0; k < dep->names->len && !orphan_cause; k++) {
				const gchar *name = g_ptr_array_index (dep->names, k);
				gchar *one;

				if (deps_need (deps, name))
					continue;
				one = g_strdup_printf ("problem with %s", name);
				rows_add (items, item_new (one));
				g_free (one);
				all_orphans = FALSE;
			}
			break;
		case DEP_PLAIN:
			row = g_strdup (dep->what);
			all_orphans = FALSE;
			break;
		case DEP_ORPHAN:
		default:
			break;
		}
		if (row != NULL) {
			rows_add (items, item_new (row));
			g_free (row);
		}
	}
	/* One row per orphan, after the others; usually they are the only rows. */
	for (i = 0; i < orphans->len; i++) {
		gchar *row = g_strdup_printf ("%s is installed, but no update server offers it any more",
					      (const gchar *) g_ptr_array_index (orphans, i));

		rows_add (items, item_new (row));
		g_free (row);
	}
	if (items->len == 0)
		all_orphans = FALSE;
	g_ptr_array_free (orphans, TRUE);
	g_ptr_array_free (deps, TRUE);
	return compose (lead, all_orphans ? BODY_ORPHAN : BODY_DEP, items, "", "");
}

/*
 * T23: the first line that names the failed check. zypper's question
 * repeats it ("... from repository 'x'. Continue? [yes/no] (no): no"), so
 * a line without the question comes first when there is one.
 */
static gchar *
bad_file_text (const AtroposLog *log, const gchar *lead)
{
	GPtrArray *items = rows_new ();
	const gchar *first = NULL;
	guint i;

	for (i = 0; i < log->lines->len; i++) {
		if (!line_is_bad_file (LOG_LOWER (log, i)))
			continue;
		if (first == NULL)
			first = LOG_LINE (log, i);
		if (strstr (LOG_LINE (log, i), "? [") == NULL) {
			first = LOG_LINE (log, i);
			break;
		}
	}
	if (first != NULL)
		g_ptr_array_add (items, item_new (first));
	return compose (lead, BODY_BAD_FILE, items, "", "");
}

/* T9: the lock line itself, or else the first line that is not noise. */
static gchar *
lock_text (const AtroposLog *log, const gchar *lead)
{
	GPtrArray *items = rows_new ();
	const gchar *first = NULL;
	guint i;

	for (i = 0; i < log->lines->len && first == NULL; i++) {
		if (line_is_lock (LOG_LOWER (log, i)))
			first = LOG_LINE (log, i);
	}
	for (i = 0; i < log->lines->len && first == NULL; i++) {
		if (!failure_line_is_wrapper (LOG_LINE (log, i)))
			first = LOG_LINE (log, i);
	}
	if (first != NULL)
		g_ptr_array_add (items, item_new (first));
	return compose (lead, BODY_LOCK, items, "", "");
}

/*
 * T7, anything else: the last lines that are not noise. The head of the
 * log is the transactional-update banner (log_parse drops zypper's package
 * list); the reason is at the end. Read from the end, so a repeated line keeps its last
 * place and the final line is always shown; stop at ATROPOS_ITEMS_MAX or
 * when the next line would not fit.
 */
static gchar *
plain_reason_text (const AtroposLog *log, const gchar *lead)
{
	GPtrArray *items = rows_new ();
	gsize room = ATROPOS_TEXT_MAX - strlen (lead) - 1 - strlen (BODY_OTHER) -
		strlen (" Details: ") - ATROPOS_TAIL_ROOM;
	gsize used = 0;
	guint i = log->lines->len;
	guint a;
	guint b;

	while (i-- > 0 && items->len < ATROPOS_ITEMS_MAX) {
		gchar *item;
		gsize add;

		if (failure_line_is_wrapper (LOG_LINE (log, i)))
			continue;
		item = item_new (LOG_LINE (log, i));
		if (rows_have (items, item)) {
			g_free (item);
			continue;
		}
		add = strlen (item) + (items->len > 0 ? strlen (ATROPOS_BULLET) : 0);
		if (items->len > 0 && used + add > room) {
			g_free (item);
			break;
		}
		used += add;
		g_ptr_array_add (items, item);
	}
	/* Collected newest first; shown in log order. */
	for (a = 0, b = items->len; b > a + 1; a++, b--) {
		gpointer swap = items->pdata[a];

		items->pdata[a] = items->pdata[b - 1];
		items->pdata[b - 1] = swap;
	}
	return compose (lead, BODY_OTHER, items, "", "");
}

static gboolean
log_is_only_noise (const AtroposLog *log)
{
	guint i;

	for (i = 0; i < log->lines->len; i++) {
		if (!failure_line_is_wrapper (LOG_LINE (log, i)))
			return FALSE;
	}
	return TRUE;
}

/* The last line that is not noise, or NULL. */
static gchar *
last_reason_line (const AtroposLog *log)
{
	guint i = log->lines->len;

	while (i-- > 0) {
		if (!failure_line_is_wrapper (LOG_LINE (log, i)))
			return g_strdup (LOG_LINE (log, i));
	}
	return NULL;
}

/* T8: only noise. The exit code is all there is. */
static gchar *
noise_text (const AtroposLog *log, gint exit_code, const gchar *lead)
{
	GPtrArray *items = rows_new ();
	gint code = embedded_command_exit (log, exit_code);

	if (code > 0)
		g_ptr_array_add (items, g_strdup_printf ("error code %d", code));
	return compose (lead, BODY_NOISE, items, "", ".");
}

/* One reason, as log_reason () decides. Never NULL. */
static gchar *
log_failure_text (const AtroposLog *log, gint exit_code, const gchar *lead)
{
	switch (log_reason (log, exit_code)) {
	case REASON_LOCK:
		return lock_text (log, lead);
	case REASON_KEY:
		return compose (lead, BODY_KEY, NULL, "", "");
	case REASON_BAD_FILE:
		return bad_file_text (log, lead);
	case REASON_MISSING:
		return missing_download_text (log, lead);
	case REASON_LICENSE:
		return compose (lead, BODY_LICENSE, NULL, "", "");
	case REASON_CONFLICT:
		return file_conflict_text (log, lead);
	case REASON_SCRIPT:
		return scriptlet_failure_text (log, lead);
	case REASON_DISK:
		return compose (lead, BODY_DISK, NULL, "", "");
	case REASON_DEP:
		return dep_problem_text (log, lead);
	case REASON_OTHER:
	default:
		break;
	}
	if (log->lines->len == 0)
		return atropos_error_text (NULL, exit_code);
	if (log_is_only_noise (log))
		return noise_text (log, exit_code, lead);
	return plain_reason_text (log, lead);
}

/*
 * The journal gets the same text, so a check that failed at login can
 * still be explained later.
 */
static void
fail_job (PkBackendJob *job, PkErrorEnum code, const gchar *text)
{
	gchar *reason = atropos_error_text (text, -1);
	gchar *shown = atropos_display_text (reason, ATROPOS_TEXT_MAX);

	g_free (reason);

	g_warning ("atropos: %s: %s", pk_error_enum_to_string (code), shown);
	/*
	 * PackageKit turns GPG_FAILURE into the exit "need untrusted", and pkcon
	 * and other PkTask clients then run the update again without
	 * ONLY_TRUSTED: for ever with pkcon -y. Nothing here installs unsigned
	 * software, so the job simply failed. An exit set first is kept.
	 */
	if (code == PK_ERROR_ENUM_GPG_FAILURE && pk_backend_job_get_exit_code (job) == PK_EXIT_ENUM_UNKNOWN)
		pk_backend_job_set_exit_code (job, PK_EXIT_ENUM_FAILED);
	pk_backend_job_error_code (job, code, "%s", shown);
	pk_backend_job_finished (job);
	g_free (shown);
}

/* &lt; &gt; &amp; &quot; &apos; and numeric references, in place of the entity. */
static void
xml_unescape_into (GString *out, const gchar *text, gsize len)
{
	static const struct { const gchar *name; gchar c; } named[] = {
		{ "&lt;", '<' }, { "&gt;", '>' }, { "&amp;", '&' }, { "&quot;", '"' }, { "&apos;", '\'' },
	};
	gsize i = 0;

	while (i < len) {
		gboolean done = FALSE;
		guint n;

		if (text[i] != '&') {
			g_string_append_c (out, text[i++]);
			continue;
		}
		for (n = 0; n < G_N_ELEMENTS (named) && !done; n++) {
			gsize nl = strlen (named[n].name);

			if (i + nl <= len && strncmp (text + i, named[n].name, nl) == 0) {
				g_string_append_c (out, named[n].c);
				i += nl;
				done = TRUE;
			}
		}
		if (!done && i + 2 < len && text[i + 1] == '#') {
			const gchar *semi = memchr (text + i, ';', len - i);

			if (semi != NULL && semi - (text + i) <= 10) {
				gboolean hex = text[i + 2] == 'x' || text[i + 2] == 'X';
				gunichar c = (gunichar) g_ascii_strtoull (text + i + (hex ? 3 : 2), NULL, hex ? 16 : 10);

				if (c != 0 && g_unichar_validate (c))
					g_string_append_unichar (out, c);
				i = (gsize) (semi - text) + 1;
				done = TRUE;
			}
		}
		if (!done)
			g_string_append_c (out, text[i++]);
	}
}

/*
 * A check runs zypper --xmlout, so a solver conflict arrives as
 * <message type="info">Problem: ...</message> and a <prompt> whose
 * <description> holds the problem and its solutions. The failure parser
 * reads plain lines, so keep the text of each element and drop the tags,
 * the declaration and the <option> menu. Plain text passes through.
 */
static gchar *
xml_log_to_text (const gchar *text)
{
	GString *out;
	const gchar *p;

	if (text == NULL)
		return g_strdup ("");
	p = text;
	while (g_ascii_isspace (*p))
		p++;
	if (!g_str_has_prefix (p, "<?xml") && !g_str_has_prefix (p, "<stream"))
		return g_strdup (text);

	out = g_string_new (NULL);
	while (*p != '\0') {
		if (*p == '<') {
			const gchar *end = strchr (p, '>');

			if (end == NULL)
				break;
			/* A tag ends a line, so <message>a</message><message>b</message> stays two lines. */
			if (out->len > 0 && out->str[out->len - 1] != '\n')
				g_string_append_c (out, '\n');
			p = end + 1;
		} else {
			const gchar *end = strchr (p, '<');
			gsize len = end != NULL ? (gsize) (end - p) : strlen (p);

			xml_unescape_into (out, p, len);
			p += len;
		}
	}
	return g_string_free (out, FALSE);
}

/* stdout, then stderr. Only for failure text; the XML parser reads stdout alone. */
static gchar *
command_log (const AtroposRun *run)
{
	gchar *output;
	gchar *joined;

	if (run->error != NULL)
		return g_strdup (run->error);
	output = xml_log_to_text (run->output);
	if (run->stderr_text == NULL || run->stderr_text[0] == '\0')
		return output;
	if (output[0] == '\0') {
		g_free (output);
		return g_strdup (run->stderr_text);
	}
	joined = g_strconcat (output, "\n", run->stderr_text, NULL);
	g_free (output);
	return joined;
}

/*
 * The text and code fail_command sends. The update (run->item_id) and a
 * check differ in the lead and in the codes Discover would drop.
 */
static gchar *
run_failure_text (const AtroposRun *run, PkErrorEnum *code_out)
{
	const gchar *lead = run->item_id != NULL ? LEAD_UPDATE : LEAD_CHECK;
	AtroposLog *log;
	gchar *raw;
	gchar *text;
	PkErrorEnum code;

	if (run->cancelled) {
		*code_out = PK_ERROR_ENUM_TRANSACTION_CANCELLED;
		return g_strdup (TEXT_CANCELLED);
	}
	if (run->error != NULL) {
		/* T22: GLib's "Failed to execute child process ..." */
		GPtrArray *items = rows_new ();

		g_ptr_array_add (items, item_new (run->error));
		*code_out = PK_ERROR_ENUM_FAILED_INITIALIZATION;
		return compose (lead, BODY_SPAWN, items, "", "");
	}
	raw = command_log (run);
	log = log_parse (raw);
	text = log_failure_text (log, run->exit_code, lead);
	code = log_error_code (log, run->exit_code);
	*code_out = run->item_id != NULL ? update_error_code (code) : code;
	log_free (log);
	g_free (raw);
	return text;
}

static void
fail_command (PkBackendJob *job, const AtroposRun *run)
{
	PkErrorEnum code;
	gchar *text = run_failure_text (run, &code);

	fail_job (job, code, text);
	g_free (text);
}

/*
 * At login the notifier checks before the network is up, and zypper
 * fails in under a second. Wait for a route first. If the monitor still
 * says offline, try anyway: it can be wrong behind some VPN and static
 * setups, and zypper gives the real answer. The wait is part of the
 * check's limit: it ends at DEADLINE too.
 */
static void
wait_for_network (PkBackendJob *job, PkBackend *backend, gint64 deadline)
{
	gint64 until = MIN (g_get_monotonic_time () + ATROPOS_NETWORK_WAIT_SECS * ATROPOS_SECOND_US, deadline);
	gint64 now;

	while (!pk_backend_is_online (backend) && (now = g_get_monotonic_time ()) < until &&
	       !pk_backend_job_is_cancelled (job))
		g_usleep ((gulong) MIN (ATROPOS_SECOND_US / 2, until - now));
}

/* T12: the servers did not answer. The last reason line is the one detail. */
static gchar *
unreachable_text (const AtroposLog *log)
{
	gchar *reason = last_reason_line (log);
	gchar *item = reason != NULL ? item_new (reason) : NULL;
	gchar *text = g_strdup_printf ("Could not check for updates because the update "
				       "servers could not be reached. This is usually "
				       "temporary. Try again in a few minutes.%s%s",
				       item != NULL ? " Details: " : "",
				       item != NULL ? item : "");

	g_free (item);
	g_free (reason);
	return text;
}

/*
 * A check that cannot reach the servers says so in one sentence. zypper's
 * text about mirrors and repository aliases does not help someone whose
 * Wi-Fi is off. While the network monitor says offline, a reason the log
 * names (a key, a file that failed its check, a lock, ...) still comes
 * first: zypper may have reached the servers all the same.
 */
static void
fail_check (PkBackendJob *job, PkBackend *backend, const AtroposRun *run)
{
	AtroposLog *log;
	gchar *raw;
	PkErrorEnum code;
	gboolean online;

	if (run->cancelled || run->error != NULL) {
		fail_command (job, run);
		return;
	}
	if (run->timed_out) {
		if (!pk_backend_is_online (backend))
			fail_job (job, PK_ERROR_ENUM_NO_NETWORK,
				  "Could not check for updates because this computer is not "
				  "connected to the internet. Connect to a network and check again.");
		else
			fail_job (job, PK_ERROR_ENUM_REPO_NOT_AVAILABLE,
				  "Could not check for updates because the update servers did not "
				  "answer in time. The connection may be slow or unstable. "
				  "Try again later.");
		return;
	}
	raw = command_log (run);
	log = log_parse (raw);
	code = log_error_code (log, run->exit_code);
	online = pk_backend_is_online (backend);
	if (!online && log_reason (log, run->exit_code) == REASON_OTHER) {
		fail_job (job, PK_ERROR_ENUM_NO_NETWORK,
			  "Could not check for updates because this computer is not "
			  "connected to the internet. Connect to a network and check again.");
	} else if (online && (code == PK_ERROR_ENUM_NO_NETWORK || code == PK_ERROR_ENUM_REPO_NOT_AVAILABLE)) {
		gchar *text = unreachable_text (log);

		fail_job (job, code, text);
		g_free (text);
	} else {
		fail_command (job, run);
	}
	log_free (log);
	g_free (raw);
}

/*
 * A check command gets the whole seconds left before DEADLINE. With 1 s or
 * less left it does not start, because run_command reads 0 as no limit:
 * RUN then reads as a command that stopped at the limit, and fail_check
 * sends T12's time-out text.
 */
static gboolean
run_check (PkBackendJob *job, gchar **argv, AtroposRun *run, gint64 deadline)
{
	gint64 left = deadline - g_get_monotonic_time ();

	if (left <= G_USEC_PER_SEC) {
		memset (run, 0, sizeof *run);
		run->exit_code = -1;
		run->timed_out = TRUE;
		return FALSE;
	}
	return run_command (job, argv, run, (guint) MIN (left / G_USEC_PER_SEC, (gint64) G_MAXUINT), NULL);
}

/*
 * A check is zypper dup --dry-run with the options transactional-update
 * dup gives zypper. No --auto-agree-with-licenses: transactional-update
 * never passes it, so a license that needs a yes is refused here, before
 * the person clicks Update All. -y is a command option on zypper 1.14.
 * Such a dry run exits 4 after a complete summary: only a run that
 * succeeded is parsed and cached.
 *
 * So the dry run catches wrong options, licenses and every problem the
 * solver sees. It cannot catch what only installing shows: two packages
 * with the same file, a setup script that fails (some write to /boot
 * through tukit's bind mount), an EFI system partition without space, or
 * repository metadata that changed between the check and the update. A
 * check that passes does not promise that the update will.
 *
 * Discover has no Cancel while it checks, so the whole check, the network
 * wait included, has one limit.
 */
static gboolean
collect_updates (PkBackendJob *job, PkBackend *backend, GPtrArray **pkgs_out)
{
	gint64 check_deadline = g_get_monotonic_time () + (gint64) ATROPOS_CHECK_TIMEOUT_SECS * ATROPOS_SECOND_US;
	AtroposRun refresh;
	AtroposRun dup;
	gchar *refresh_argv[] = {
		"/usr/bin/zypper", "--non-interactive", "refresh", NULL,
	};
	gchar *dup_argv[] = {
		"/usr/bin/zypper", "--xmlout", "--non-interactive",
		"--no-cd",
		"dup", "--dry-run", "-y", "--auto-agree-with-product-licenses",
		NULL,
	};
	gchar *parse_error = NULL;
	guint64 download_size = 0;
	guint64 installed_size = 0;
	GPtrArray *vendors = NULL;
	GPtrArray *pkgs;

	pk_backend_job_set_status (job, PK_STATUS_ENUM_REFRESH_CACHE);
	/* The wait can take 45 seconds. Clients other than Discover can cancel it. */
	pk_backend_job_set_allow_cancel (job, TRUE);
	wait_for_network (job, backend, check_deadline);
	if (pk_backend_job_is_cancelled (job)) {
		fail_job (job, PK_ERROR_ENUM_TRANSACTION_CANCELLED,
			  "Stopped before it finished. Nothing was changed.");
		return FALSE;
	}
	if (!run_check (job, refresh_argv, &refresh, check_deadline)) {
		fail_check (job, backend, &refresh);
		atropos_run_clear (&refresh);
		return FALSE;
	}
	atropos_run_clear (&refresh);

	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	if (!run_check (job, dup_argv, &dup, check_deadline)) {
		/* The dry run refreshes the openSUSE service, so it can stall too. */
		if (dup.timed_out)
			fail_check (job, backend, &dup);
		else
			fail_command (job, &dup);
		atropos_run_clear (&dup);
		return FALSE;
	}

	/* stdout only. stderr is a warning or a later failure, not XML. */
	pkgs = parse_dry_run (dup.output != NULL ? dup.output : "", &parse_error, &download_size,
			      &installed_size, &vendors);
	atropos_run_clear (&dup);
	if (pkgs == NULL) {
		/* GMarkup's "Error on line ...": T7 with the parser's message. */
		GPtrArray *items = rows_new ();
		gchar *text;

		g_ptr_array_add (items, item_new (parse_error));
		text = compose (LEAD_CHECK, BODY_OTHER, items, "", "");
		fail_job (job, PK_ERROR_ENUM_INTERNAL_ERROR, text);
		g_free (text);
		g_free (parse_error);
		return FALSE;
	}
	if (parse_error != NULL) {
		/* zypper exited 0 with an error message and no packages: read it as a failure log. */
		AtroposLog *log = log_parse (parse_error);
		gchar *text = log_failure_text (log, 0, LEAD_CHECK);

		fail_job (job, log_error_code (log, 0), text);
		g_free (text);
		log_free (log);
		g_free (parse_error);
		g_ptr_array_free (pkgs, TRUE);
		g_ptr_array_free (vendors, TRUE);
		return FALSE;
	}
	write_cache (pkgs);
	write_download_size (download_size, installed_size);
	write_vendors (vendors);
	g_ptr_array_free (vendors, TRUE);
	*pkgs_out = pkgs;
	return TRUE;
}

static guint64
size_add (guint64 a, guint64 b)
{
	return a > G_MAXUINT64 - b ? G_MAXUINT64 : a + b;
}

/*
 * BYTES in T18's format (g_format_size_full, IEC units), rounded up to the
 * next value that format shows (one decimal of its unit), so that T24's
 * SHORT never shows less than is missing.
 */
static gchar *
size_text_up (guint64 bytes)
{
	guint64 unit = 1024;
	guint64 tenths;
	guint64 up = bytes;

	if (bytes >= unit) {
		while (unit <= G_MAXUINT64 / 1024 && bytes >= unit * 1024)
			unit *= 1024;
		tenths = bytes / unit * 10 + ((bytes % unit) * 10 + unit - 1) / unit;
		up = tenths / 10 > G_MAXUINT64 / unit ? G_MAXUINT64 :
			size_add (tenths / 10 * unit, ((tenths % 10) * unit + 9) / 10);
	}
	return g_format_size_full (up, G_FORMAT_SIZE_IEC_UNITS);
}

/*
 * BYTES in T18's format, rounded down to the value that format shows (one
 * decimal of its unit), so that T24's FREE never shows more than there is:
 * an ESP one byte below 32 MiB reads "has 31.9 MiB free", not "32.0 MiB".
 */
static gchar *
size_text_down (guint64 bytes)
{
	guint64 unit = 1024;
	guint64 tenths;
	guint64 down = bytes;

	if (bytes >= unit) {
		while (unit <= G_MAXUINT64 / 1024 && bytes >= unit * 1024)
			unit *= 1024;
		tenths = bytes / unit * 10 + (bytes % unit) * 10 / unit;
		down = size_add (tenths / 10 * unit, ((tenths % 10) * unit + 9) / 10);
	}
	return g_format_size_full (down, G_FORMAT_SIZE_IEC_UNITS);
}

/*
 * The EFI system partition: the vfat file system at /efi, /boot or
 * /boot/efi, the first of these in bootctl's order. For each, the last
 * mountinfo entry with that mount point is what a path there reaches, and it
 * counts only as vfat. So an autofs entry there does not count, and statvfs
 * never starts that mount from the job thread. Mount points with a space are
 * escaped (\040), so no field holds one. Other vfat file systems, such as
 * USB sticks under /run/media, never count. NULL: no ESP, or mountinfo could
 * not be read.
 */
static const gchar *
esp_mount_point (void)
{
	static const gchar *const points[] = { "/efi", "/boot", "/boot/efi" };
	gboolean vfat[G_N_ELEMENTS (points)] = { FALSE };
	gchar *text = NULL;
	gchar **lines;

	if (!g_file_get_contents (atropos_path (ATROPOS_MOUNTINFO), &text, NULL, NULL))
		return NULL;
	lines = g_strsplit (text, "\n", -1);
	g_free (text);
	for (guint i = 0; lines[i] != NULL; i++) {
		/* ID, parent, major:minor, root, mount point, options, optional fields, "-", type, source, options */
		gchar **fields = g_strsplit (lines[i], " ", -1);
		guint n = g_strv_length (fields);
		guint sep = 6;

		while (sep < n && strcmp (fields[sep], "-") != 0)
			sep++;
		for (guint p = 0; sep + 1 < n && p < G_N_ELEMENTS (points); p++) {
			if (strcmp (fields[4], points[p]) == 0)
				vfat[p] = strcmp (fields[sep + 1], "vfat") == 0;
		}
		g_strfreev (fields);
	}
	g_strfreev (lines);
	for (guint p = 0; p < G_N_ELEMENTS (points); p++) {
		if (vfat[p])
			return points[p];
	}
	return NULL;
}

/*
 * Free space before Update All. TRUE: go on. FALSE: the job has failed with
 * T24 and NO_SPACE_ON_DEVICE, and nothing was started. update_thread calls
 * it once, before transactional-update runs.
 *
 * The root needs the last check's download, half its installed size and
 * ATROPOS_SPACE_MARGIN_BYTES; without a cached size, the margin alone. It
 * refuses nothing it cannot measure: a failed statvfs, or a need larger
 * than the whole file system (a wrong size from a repository must not block
 * every update). The ESP needs ATROPOS_ESP_MIN_BYTES for every update;
 * without an ESP, or when it cannot be measured, it is not checked. Both
 * only read.
 */
#ifdef ATROPOS_PK_TEST
static gboolean atropos_test_space_refuse;
#endif
static gboolean
space_check (PkBackendJob *job, const gchar *package_id)
{
	guint64 need;
	guint64 avail = 0;
	guint64 total = 0;
	guint64 esp_avail = 0;
	guint64 esp_total = 0;
	const gchar *esp;
	gboolean root_short;
	gboolean esp_short;
	gchar *text;

	(void) package_id;
#ifdef ATROPOS_PK_TEST
	if (atropos_test_space_refuse) {
		text = g_strdup_printf (LEAD_UPDATE " " BODY_SPACE " Details: " SPACE_DETAILS
					ATROPOS_BULLET ESP_DETAILS ".", "2.2 GiB", "3.3 GiB", "1.1 GiB",
					"32.0 MiB", "20.0 MiB");

		fail_job (job, PK_ERROR_ENUM_NO_SPACE_ON_DEVICE, text);
		g_free (text);
		return FALSE;
	}
#endif
	need = size_add (size_add (read_download_size (), read_installed_size () / 2), ATROPOS_SPACE_MARGIN_BYTES);
	root_short = atropos_fs_space ("/", &avail, &total) && need <= total && avail < need;
	esp = esp_mount_point ();
	esp_short = esp != NULL && atropos_fs_space (esp, &esp_avail, &esp_total) &&
		esp_avail < ATROPOS_ESP_MIN_BYTES;
	if (!root_short && !esp_short)
		return TRUE;

	{
		gchar *short_text = size_text_up (need - (root_short ? avail : 0));
		gchar *need_text = g_format_size_full (need, G_FORMAT_SIZE_IEC_UNITS);
		gchar *free_text = size_text_down (avail);
		gchar *esp_min_text = g_format_size_full (ATROPOS_ESP_MIN_BYTES, G_FORMAT_SIZE_IEC_UNITS);
		gchar *esp_free_text = size_text_down (esp_avail);

		if (root_short && esp_short)
			text = g_strdup_printf (LEAD_UPDATE " " BODY_SPACE " Details: " SPACE_DETAILS
						ATROPOS_BULLET ESP_DETAILS ".", short_text, need_text, free_text,
						esp_min_text, esp_free_text);
		else if (root_short)
			text = g_strdup_printf (LEAD_UPDATE " " BODY_SPACE " Details: " SPACE_DETAILS ".",
						short_text, need_text, free_text);
		else
			text = g_strdup_printf (LEAD_UPDATE " " BODY_SPACE_BOOT " Details: " ESP_DETAILS ".",
						esp_min_text, esp_free_text);
		g_free (short_text);
		g_free (need_text);
		g_free (free_text);
		g_free (esp_min_text);
		g_free (esp_free_text);
	}
	fail_job (job, PK_ERROR_ENUM_NO_SPACE_ON_DEVICE, text);
	g_free (text);
	return FALSE;
}

typedef struct {
	gchar *stamp;
} AtroposNotify;

/* One notification is in flight. The file is written only after success. */
static GMutex atropos_notify_lock;
static gboolean atropos_notify_inflight;

static void
notify_release (void)
{
	g_mutex_lock (&atropos_notify_lock);
	atropos_notify_inflight = FALSE;
	g_mutex_unlock (&atropos_notify_lock);
}

static gboolean
notify_claim (void)
{
	gboolean claimed;

	g_mutex_lock (&atropos_notify_lock);
	claimed = !atropos_notify_inflight;
	if (claimed)
		atropos_notify_inflight = TRUE;
	g_mutex_unlock (&atropos_notify_lock);
	return claimed;
}

static void
reap_notify (GPid pid, gint status, gpointer user_data)
{
	AtroposNotify *note = user_data;

	if (WIFEXITED (status) && WEXITSTATUS (status) == 0)
		g_file_set_contents (atropos_path (ATROPOS_NOTIFIED_FILE), note->stamp, -1, NULL);
	g_free (note->stamp);
	g_free (note);
	g_spawn_close_pid (pid);
	notify_release ();
}

/*
 * The account name and home of UID, copied. getpwuid() returns a static
 * buffer that another thread of packagekitd can overwrite, and this runs
 * in a job thread.
 */
#ifdef ATROPOS_PK_TEST
/*
 * Build roots have no account with a uid of 1000 or more. The notification
 * test names one here, and lookup_user answers for it without the account
 * database. Every other uid goes through getpwuid_r as in the real backend.
 */
static guint test_account_uid;
#endif
static gboolean
lookup_user (uid_t uid, gchar **name_out, gchar **home_out)
{
	struct passwd pwd;
	struct passwd *result = NULL;
	glong size = sysconf (_SC_GETPW_R_SIZE_MAX);
	gchar *buf;
	gint r;

#ifdef ATROPOS_PK_TEST
	if (test_account_uid != 0 && uid == (uid_t) test_account_uid) {
		*name_out = g_strdup ("atropos-tester");
		*home_out = g_strdup ("/home/atropos-tester");
		return TRUE;
	}
#endif
	if (size <= 0)
		size = 16384;
	for (;;) {
		buf = g_malloc ((gsize) size);
		r = getpwuid_r (uid, &pwd, buf, (gsize) size, &result);
		if (r != ERANGE || size >= 1024 * 1024)
			break;
		g_free (buf);
		size *= 2;
	}
	if (r != 0 || result == NULL || pwd.pw_name == NULL || pwd.pw_name[0] == '\0') {
		g_free (buf);
		return FALSE;
	}
	*name_out = g_strdup (pwd.pw_name);
	*home_out = g_strdup (pwd.pw_dir != NULL ? pwd.pw_dir : "/");
	g_free (buf);
	return TRUE;
}

/*
 * Tell the session that clicked Update. packagekitd is root, and the
 * session bus rejects a root connection, so this is a short-lived
 * process running as that user. A failure leaves the update staged and
 * leaves the stamp unset. Only the update transaction calls this. A
 * later check must not, or the popup appears after Discover is closed.
 */
static void
notify_update_installed (PkBackendJob *job)
{
	guint uid = pk_backend_job_get_uid (job);
	struct stat st;
	gchar *stamp = NULL;
	gchar *previous = NULL;
	gchar *username = NULL;
	gchar *home = NULL;
	gchar *bus = NULL;
	gchar *runtime = NULL;
	gchar *env_bus = NULL;
	gchar *env_runtime = NULL;
	gchar *env_home = NULL;
	gchar *argv[24];
	gchar *envp[5];
	AtroposNotify *note = NULL;
	GPid pid = 0;
	GError *error = NULL;
	guint n = 0;
	gboolean claimed = FALSE;

	if (uid < 1000)
		return;
	bus = g_strdup_printf ("/run/user/%u/bus", uid);
	if (!g_file_test (atropos_path (bus), G_FILE_TEST_EXISTS))
		goto out;
	if (stat (atropos_path (ATROPOS_REBOOT_FILE), &st) == 0)
		stamp = g_strdup_printf ("%lld\n", (long long) st.st_mtime);
	else
		stamp = g_strdup ("staged\n");
	if (g_file_get_contents (atropos_path (ATROPOS_NOTIFIED_FILE), &previous, NULL, NULL) &&
	    g_strcmp0 (previous, stamp) == 0)
		goto out;
	if (!notify_claim ())
		goto out;
	claimed = TRUE;
	if (!lookup_user ((uid_t) uid, &username, &home))
		goto out;
	runtime = g_strdup_printf ("/run/user/%u", uid);
	env_bus = g_strdup_printf ("DBUS_SESSION_BUS_ADDRESS=unix:path=%s", bus);
	env_runtime = g_strdup_printf ("XDG_RUNTIME_DIR=%s", runtime);
	env_home = g_strdup_printf ("HOME=%s", home);
	argv[n++] = (gchar *) atropos_path ("/usr/sbin/runuser");
	argv[n++] = "-u";
	argv[n++] = username;
	argv[n++] = "-m";
	argv[n++] = "--";
	argv[n++] = (gchar *) atropos_path ("/usr/bin/gdbus");
	argv[n++] = "call";
	argv[n++] = "--session";
	argv[n++] = "--dest";
	argv[n++] = "org.freedesktop.Notifications";
	argv[n++] = "--object-path";
	argv[n++] = "/org/freedesktop/Notifications";
	argv[n++] = "--method";
	argv[n++] = "org.freedesktop.Notifications.Notify";
	argv[n++] = ATROPOS_NOTIFY_APP;
	argv[n++] = ATROPOS_NOTIFY_REPLACES;
	argv[n++] = "system-software-update";
	argv[n++] = ATROPOS_NOTIFY_TITLE;
	argv[n++] = ATROPOS_NOTIFY_BODY;
	argv[n++] = ATROPOS_NOTIFY_ACTIONS;
	argv[n++] = ATROPOS_NOTIFY_HINTS;
	argv[n++] = ATROPOS_NOTIFY_EXPIRE;
	argv[n++] = NULL;
	envp[0] = env_bus;
	envp[1] = env_runtime;
	envp[2] = env_home;
	envp[3] = "PATH=/usr/bin:/usr/sbin:/bin";
	envp[4] = NULL;
	if (!g_spawn_async (NULL, argv, envp,
			    G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
			    NULL, NULL, &pid, &error)) {
		g_clear_error (&error);
		goto out;
	}
	note = g_new0 (AtroposNotify, 1);
	note->stamp = stamp;
	stamp = NULL;
	claimed = FALSE;
	g_child_watch_add (pid, reap_notify, note);
out:
	if (claimed)
		notify_release ();
	g_free (stamp);
	g_free (previous);
	g_free (username);
	g_free (home);
	g_free (bus);
	g_free (runtime);
	g_free (env_bus);
	g_free (env_runtime);
	g_free (env_home);
}

/*
 * Discover's update page shows "Updates will be installed after the
 * system is restarted" and a Restart button only when its updater's
 * needsReboot is set. With UseOfflineUpdates=false, the one thing that
 * sets it is the daemon's RestartSchedule signal; it ignores a
 * transaction's RequireRestart. packagekitd emits that signal only after
 * upgrading itself, so send it here. packagekitd owns its bus name on
 * GLib's shared system bus connection, which this returns, so the signal
 * comes from org.freedesktop.PackageKit.
 */
static void
announce_restart (void)
{
	GDBusConnection *bus;
	GError *error = NULL;

	bus = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	if (bus == NULL) {
		g_warning ("atropos: no system bus for RestartSchedule: %s", error->message);
		g_error_free (error);
		return;
	}
	if (!g_dbus_connection_emit_signal (bus, NULL, "/org/freedesktop/PackageKit",
					    "org.freedesktop.PackageKit", "RestartSchedule",
					    NULL, &error)) {
		g_warning ("atropos: RestartSchedule: %s", error->message);
		g_error_free (error);
	}
	g_object_unref (bus);
}

static void
finish_reboot_required (PkBackendJob *job, const gchar *package_id)
{
	notify_update_installed (job);
	announce_restart ();
	pk_backend_job_set_status (job, PK_STATUS_ENUM_FINISHED);
	pk_backend_job_require_restart (job, PK_RESTART_ENUM_SYSTEM, package_id);
	pk_backend_job_finished (job);
}

/* Copies of the call arguments, owned by the job thread. */
typedef struct {
	PkBackend *backend;
	PkBitfield filters;
	PkBitfield flags;
	gchar **ids;
} AtroposJob;

static void
atropos_job_free (gpointer data)
{
	AtroposJob *aj = data;

	g_strfreev (aj->ids);
	g_free (aj);
}

static void
start_thread (PkBackendJob *job, PkBackendJobThreadFunc func, PkBackend *backend,
	      PkBitfield filters, PkBitfield flags, gchar **ids)
{
	AtroposJob *aj = g_new0 (AtroposJob, 1);

	aj->backend = backend;
	aj->filters = filters;
	aj->flags = flags;
	aj->ids = g_strdupv (ids);
	if (!pk_backend_job_thread_create (job, func, aj, atropos_job_free)) {
		atropos_job_free (aj);
		fail_job (job, PK_ERROR_ENUM_INTERNAL_ERROR,
			  "The updater could not start. Nothing was changed. Try again. "
			  "If this keeps happening, restart the computer.");
	}
}

const gchar *
pk_backend_get_description (PkBackend *backend)
{
	(void) backend;
	return "AtropOS transactional-update";
}

const gchar *
pk_backend_get_author (PkBackend *backend)
{
	(void) backend;
	return "ahjolinna <ahjolinna@yahoo.com>";
}

void
pk_backend_initialize (GKeyFile *conf, PkBackend *backend)
{
	(void) conf;
	(void) backend;
}

void
pk_backend_destroy (PkBackend *backend)
{
	(void) backend;
}

/*
 * PackageKit advertises Cancel only when this symbol exists. It has
 * already cancelled the job's GCancellable by the time it calls here, and
 * run_command polls that, so there is nothing more to do.
 */
void
pk_backend_cancel (PkBackend *backend, PkBackendJob *job)
{
	(void) backend;
	(void) job;
}

static void
get_updates_thread (PkBackendJob *job, GVariant *params, gpointer user_data)
{
	AtroposJob *aj = user_data;
	GPtrArray *pkgs = NULL;

	(void) params;
	if (atropos_reboot_pending ()) {
		gchar *package_id = bundle_package_id ();

		/*
		 * Discover shows its reboot page only when the check returns
		 * no packages; a row would bring Update All back. No
		 * notification here: the notifier runs this after Discover
		 * has closed. RestartSchedule brings Discover, opened after
		 * the update, to its reboot page.
		 */
		announce_restart ();
		pk_backend_job_set_status (job, PK_STATUS_ENUM_FINISHED);
		pk_backend_job_require_restart (job, PK_RESTART_ENUM_SYSTEM, package_id);
		pk_backend_job_finished (job);
		g_free (package_id);
		return;
	}

	/*
	 * Discover and the notifier both call this. Reuse a successful
	 * solve for ten minutes so the notifier does not dup --dry-run
	 * on every login refresh. A newer zypp directory or
	 * transactional-update marker drops that cache immediately.
	 */
	if (cache_is_fresh (600))
		pkgs = read_cache ();
	if (pkgs == NULL && !collect_updates (job, aj->backend, &pkgs))
		return;
	emit_system_updates (job, pkgs, read_download_size ());
	g_ptr_array_free (pkgs, TRUE);
	pk_backend_job_set_percentage (job, 100);
	/* Nothing else sets a status on the cached path. PackageKit warns about SETUP. */
	pk_backend_job_set_status (job, PK_STATUS_ENUM_FINISHED);
	pk_backend_job_finished (job);
}

void
pk_backend_get_updates (PkBackend *backend, PkBackendJob *job, PkBitfield filters)
{
	start_thread (job, get_updates_thread, backend, filters, 0, NULL);
}

void
pk_backend_refresh_cache (PkBackend *backend, PkBackendJob *job, gboolean force)
{
	(void) backend;
	/*
	 * Discover refreshes before every check, so only a forced refresh
	 * drops the list. A newer zypp marker also does (cache_is_fresh).
	 */
	if (force) {
		g_unlink (atropos_path (ATROPOS_CACHE_FILE));
		g_unlink (atropos_path (ATROPOS_SIZE_FILE));
	}
	pk_backend_job_set_status (job, PK_STATUS_ENUM_REFRESH_CACHE);
	pk_backend_job_finished (job);
}

/*
 * T19's longest text. The test build can make it shorter, so that a cut is
 * easy to check by eye.
 */
#define ATROPOS_DESCRIPTION_MAX 4000
#ifdef ATROPOS_PK_TEST
static gsize atropos_test_description_max = ATROPOS_DESCRIPTION_MAX;
#undef ATROPOS_DESCRIPTION_MAX
#define ATROPOS_DESCRIPTION_MAX atropos_test_description_max
#endif
#define ATROPOS_DESCRIPTION_INTRO "AtropOS installs these updates into a new copy of the system. " \
	"The system you are using now does not change; the updates take " \
	"effect the next time you restart the computer."

/* T19's sections, in their order: the cache's section and its word. */
static const gchar *const atropos_sections[][2] = {
	{ "upgrade", "Updated" },
	{ "install", "New" },
	{ "remove", "Removed" },
	{ "downgrade", "Older version" },
	{ "reinstall", "Reinstalled" },
};

/* " and N more." after a cut, or the "." that ends a section. */
static gsize
more_len (guint n)
{
	gchar *more;
	gsize len;

	if (n == 0)
		return 1;
	more = g_strdup_printf (" and %u more.", n);
	len = strlen (more);
	g_free (more);
	return len;
}

/*
 * The vendor sentence: at most ATROPOS_VENDOR_NAMES_MAX names, then
 * " and N more.". "" without a vendor change. The names passed
 * vendors_add.
 */
static gchar *
vendor_sentence (GPtrArray *vendors)
{
	GString *text;
	guint shown;

	if (vendors == NULL || vendors->len == 0)
		return g_strdup ("");
	text = g_string_new (" " ATROPOS_VENDOR_HEAD ": ");
	shown = MIN (vendors->len, ATROPOS_VENDOR_NAMES_MAX);
	for (guint i = 0; i < shown; i++) {
		if (i > 0)
			g_string_append (text, ", ");
		g_string_append (text, g_ptr_array_index (vendors, i));
	}
	if (vendors->len > shown)
		g_string_append_printf (text, " and %u more.", vendors->len - shown);
	else
		g_string_append_c (text, '.');
	return g_string_free (text, FALSE);
}

/*
 * Appends the package sections, "Updated: a 1-1, b 2-1.", to DESC. MAX 0:
 * all of them. Otherwise DESC stays within MAX bytes: the section where an
 * entry does not fit ends after its last whole entry with " and N more."
 * (N counts every package left out, of all sections), and the sections
 * after it are left out. FALSE: not even the first entry fits.
 */
static gboolean
bundle_sections (GString *desc, GPtrArray *pkgs, gsize max)
{
	guint total = 0;
	guint shown = 0;
	gboolean open = FALSE;	/* a section has entries and waits for its "." */

	for (guint s = 0; s < G_N_ELEMENTS (atropos_sections); s++) {
		for (guint j = 0; j < pkgs->len; j++)
			total += g_strcmp0 (((AtroposPkg *) g_ptr_array_index (pkgs, j))->section,
					    atropos_sections[s][0]) == 0;
	}
	for (guint s = 0; s < G_N_ELEMENTS (atropos_sections); s++) {
		gboolean first = TRUE;

		for (guint j = 0; j < pkgs->len; j++) {
			AtroposPkg *pkg = g_ptr_array_index (pkgs, j);
			gchar *raw;
			gchar *entry;
			gsize len;

			if (g_strcmp0 (pkg->section, atropos_sections[s][0]) != 0)
				continue;
			/* Read back from a file, so shown as text again. */
			raw = g_strdup_printf ("%s %s", pkg->name, pkg->edition);
			entry = atropos_display_text (raw, 0);
			g_free (raw);
			len = (open && first ? 1 : 0) + (first ? strlen (atropos_sections[s][1]) + 3 : 2) +
				strlen (entry);
			if (max > 0 && desc->len + len + more_len (total - shown - 1) > max) {
				g_free (entry);
				if (shown == 0)
					return FALSE;
				g_string_append_printf (desc, " and %u more.", total - shown);
				return TRUE;
			}
			if (open && first)
				g_string_append_c (desc, '.');
			if (first)
				g_string_append_printf (desc, " %s: ", atropos_sections[s][1]);
			else
				g_string_append (desc, ", ");
			g_string_append (desc, entry);
			g_free (entry);
			open = TRUE;
			first = FALSE;
			shown++;
		}
	}
	if (open)
		g_string_append_c (desc, '.');
	return TRUE;
}

/*
 * The row's details page (T19). Discover shows the description as rich
 * text in one paragraph, so it is plain sentences: the vendor sentence
 * first, then one per section of the dup. At most ATROPOS_DESCRIPTION_MAX
 * bytes; the vendor sentence is always whole. The names and editions
 * passed atropos_field when the list was made, and pass
 * atropos_display_text again because they are read back from a file.
 */
static gchar *
bundle_description (GPtrArray *pkgs, GPtrArray *vendors)
{
	GString *desc = g_string_new (ATROPOS_DESCRIPTION_INTRO);
	GString *full;
	gchar *vendor;
	gchar *shown;

	if (pkgs == NULL || pkgs->len == 0)
		return g_string_free (desc, FALSE);
	vendor = vendor_sentence (vendors);
	g_string_append (desc, vendor);
	g_free (vendor);
	full = g_string_new (desc->str);
	bundle_sections (full, pkgs, 0);
	if (full->len <= ATROPOS_DESCRIPTION_MAX) {
		g_string_free (desc, TRUE);
		return g_string_free (full, FALSE);
	}
	if (bundle_sections (desc, pkgs, ATROPOS_DESCRIPTION_MAX)) {
		g_string_free (full, TRUE);
		return g_string_free (desc, FALSE);
	}
	/* Not even one entry fits (a name of kilobytes): cut the whole text. */
	shown = atropos_display_text (full->str, ATROPOS_DESCRIPTION_MAX);
	g_string_free (full, TRUE);
	g_string_free (desc, TRUE);
	return shown;
}

/*
 * The license stays "unknown": Discover shows every other value in orange
 * too, and calls a non-SPDX one not free. The URL is the only link Discover
 * then shows, in its help for "unknown".
 */
void
pk_backend_get_details (PkBackend *backend, PkBackendJob *job, gchar **package_ids)
{
	GPtrArray *pkgs;
	GPtrArray *vendors;
	guint i;

	(void) backend;
	pkgs = read_cache ();
	vendors = read_vendors ();
	for (i = 0; package_ids != NULL && package_ids[i] != NULL; i++) {
		gchar **parts = pk_package_id_split (package_ids[i]);
		const gchar *summary = "System update";
		guint j;

		if (parts != NULL && g_strcmp0 (parts[PK_PACKAGE_ID_NAME], ATROPOS_BUNDLE_NAME) == 0) {
			gchar *desc;
			guint64 download_size = read_download_size ();
			gchar *bundle_text = NULL;
			const gchar *shown = "System updates";

			desc = bundle_description (pkgs, vendors);
			if (pkgs != NULL && pkgs->len > 0) {
				bundle_text = bundle_summary (pkgs->len, download_size);
				shown = bundle_text;
			}
			/*
			 * Discover's size column reads the installed-size field and
			 * prints Unknown when it is 0. Zypper only reports the total
			 * download, so that total is what the column shows.
			 */
			pk_backend_job_details (job, package_ids[i], shown, "unknown",
						PK_GROUP_ENUM_UNKNOWN, desc, ATROPOS_DETAILS_URL,
						(gulong) download_size, download_size);
			g_free (desc);
			g_free (bundle_text);
			g_strfreev (parts);
			continue;
		}
		if (pkgs != NULL && parts != NULL) {
			for (j = 0; j < pkgs->len; j++) {
				AtroposPkg *pkg = g_ptr_array_index (pkgs, j);
				if (g_strcmp0 (pkg->name, parts[PK_PACKAGE_ID_NAME]) == 0) {
					summary = pkg->summary;
					break;
				}
			}
		}
		pk_backend_job_details (job, package_ids[i], summary, "unknown",
					PK_GROUP_ENUM_UNKNOWN,
					"Part of the system updates. Takes effect after the next restart.",
					ATROPOS_DETAILS_URL, 0, 0);
		g_strfreev (parts);
	}
	if (pkgs != NULL)
		g_ptr_array_free (pkgs, TRUE);
	g_ptr_array_free (vendors, TRUE);
	pk_backend_job_set_status (job, PK_STATUS_ENUM_FINISHED);
	pk_backend_job_finished (job);
}

void
pk_backend_get_update_detail (PkBackend *backend, PkBackendJob *job, gchar **package_ids)
{
	guint i;
	static gchar *none[] = { NULL };

	(void) backend;
	for (i = 0; package_ids != NULL && package_ids[i] != NULL; i++) {
		pk_backend_job_update_detail (job, package_ids[i], none, none, none, none, none,
					      PK_RESTART_ENUM_SYSTEM,
					      "Installs all system updates in the background while you keep "
					      "working. They take effect the next time you restart the computer.",
					      "Restart the computer when you are ready.",
					      PK_UPDATE_STATE_ENUM_STABLE, "", "");
	}
	pk_backend_job_set_status (job, PK_STATUS_ENUM_FINISHED);
	pk_backend_job_finished (job);
}

static gchar *
resolve_name (const gchar *token)
{
	gchar **parts;
	gchar *name;

	if (token == NULL || token[0] == '\0')
		return NULL;
	/* Discover sends either an RPM name or a package-id. */
	if (strchr (token, ';') == NULL)
		return g_strdup (token);
	parts = pk_package_id_split (token);
	if (parts == NULL || parts[PK_PACKAGE_ID_NAME] == NULL || parts[PK_PACKAGE_ID_NAME][0] == '\0') {
		g_strfreev (parts);
		return NULL;
	}
	name = g_strdup (parts[PK_PACKAGE_ID_NAME]);
	g_strfreev (parts);
	return name;
}

static gboolean
resolve_wants_installed (PkBitfield filters)
{
	if (pk_bitfield_contain (filters, PK_FILTER_ENUM_NOT_INSTALLED) &&
	    !pk_bitfield_contain (filters, PK_FILTER_ENUM_INSTALLED))
		return FALSE;
	return TRUE;
}

static gboolean
resolve_wants_available (PkBitfield filters)
{
	if (pk_bitfield_contain (filters, PK_FILTER_ENUM_INSTALLED) &&
	    !pk_bitfield_contain (filters, PK_FILTER_ENUM_NOT_INSTALLED))
		return FALSE;
	return TRUE;
}

typedef struct {
	gchar *evr;
	gchar *arch;
	gchar *summary;
} AtroposInstalled;

static void
atropos_installed_free (gpointer data)
{
	AtroposInstalled *pkg = data;

	g_free (pkg->evr);
	g_free (pkg->arch);
	g_free (pkg->summary);
	g_free (pkg);
}

static void
installed_slist_free (gpointer data)
{
	g_slist_free_full (data, atropos_installed_free);
}

static GHashTable *
parse_rpm_qa (const gchar *text)
{
	GHashTable *table;
	gchar **lines;
	guint i;

	table = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, installed_slist_free);
	if (text == NULL)
		return table;
	lines = g_strsplit (text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		gchar **fields;
		AtroposInstalled *pkg;
		GSList *list;

		if (lines[i][0] == '\0')
			continue;
		fields = g_strsplit (lines[i], "\t", 4);
		if (fields[0] == NULL || fields[0][0] == '\0' || fields[1] == NULL || fields[2] == NULL) {
			g_strfreev (fields);
			continue;
		}
		pkg = g_new0 (AtroposInstalled, 1);
		/* rpm's %{EVR} shows an Epoch of 0 as "0:"; zypper's edition leaves it out. */
		pkg->evr = g_strdup (g_str_has_prefix (fields[1], "0:") ? fields[1] + 2 : fields[1]);
		pkg->arch = g_strdup (fields[2]);
		pkg->summary = atropos_display_text (fields[3] != NULL && fields[3][0] != '\0' ?
						     fields[3] : "Installed package", 0);
		list = g_hash_table_lookup (table, fields[0]);
		if (list == NULL)
			g_hash_table_insert (table, g_strdup (fields[0]), g_slist_append (NULL, pkg));
		else
			list = g_slist_append (list, pkg);	/* same head; the table keeps it */
		g_strfreev (fields);
	}
	g_strfreev (lines);
	return table;
}

static gboolean
installed_has_edition (GSList *list, const gchar *edition, const gchar *arch)
{
	GSList *link;

	for (link = list; link != NULL; link = link->next) {
		AtroposInstalled *pkg = link->data;

		if (g_strcmp0 (pkg->evr, edition) == 0 && g_strcmp0 (pkg->arch, arch) == 0)
			return TRUE;
	}
	return FALSE;
}

static void
emit_id (PkBackendJob *job, PkInfoEnum info, const gchar *name, const gchar *evr,
	 const gchar *arch, const gchar *data, const gchar *summary)
{
	gchar *package_id;

	package_id = pk_package_id_build (name, evr, arch, data);
	pk_backend_job_package (job, info, package_id, summary != NULL ? summary : "");
	g_free (package_id);
}

/*
 * The booted RPM database only changes on reboot here: updates go into the
 * next snapshot. Keep one rpm -qa until the database file changes.
 */
static GMutex atropos_rpm_lock;
static gchar *atropos_rpm_text;
static gint64 atropos_rpm_mtime;
static gint64 atropos_rpm_size;

static gchar *
cached_rpm_qa (PkBackendJob *job, gboolean *cancelled)
{
	AtroposRun rpm;
	GStatBuf st;
	gboolean have_stat;
	gchar *text = NULL;
	gchar *rpm_argv[] = {
		"/usr/bin/rpm", "--query", "--all",
		"--queryformat", "%{NAME}\t%{EVR}\t%{ARCH}\t%{SUMMARY}\n",
		NULL,
	};

	*cancelled = FALSE;
	have_stat = FALSE;
	for (guint i = 0; atropos_rpmdb_files[i] != NULL && !have_stat; i++)
		have_stat = g_stat (atropos_path (atropos_rpmdb_files[i]), &st) == 0;
	g_mutex_lock (&atropos_rpm_lock);
	if (have_stat && atropos_rpm_text != NULL &&
	    atropos_rpm_mtime == (gint64) st.st_mtime && atropos_rpm_size == (gint64) st.st_size)
		text = g_strdup (atropos_rpm_text);
	g_mutex_unlock (&atropos_rpm_lock);
	if (text != NULL)
		return text;

	if (!run_command (job, rpm_argv, &rpm, 0, NULL)) {
		*cancelled = rpm.cancelled;
		atropos_run_clear (&rpm);
		return NULL;
	}
	text = rpm.output;
	rpm.output = NULL;
	atropos_run_clear (&rpm);
	if (have_stat) {
		g_mutex_lock (&atropos_rpm_lock);
		g_free (atropos_rpm_text);
		atropos_rpm_text = g_strdup (text);
		atropos_rpm_mtime = (gint64) st.st_mtime;
		atropos_rpm_size = (gint64) st.st_size;
		g_mutex_unlock (&atropos_rpm_lock);
	}
	return text;
}

/*
 * Discover resolves AppStream components it has not matched yet, and
 * fails with "Resolve not supported by backend" without this. Unknown
 * names finish successfully. Answers come from rpm -qa and, for names in
 * the pending update, from the last check.
 */
static void
resolve_thread (PkBackendJob *job, GVariant *params, gpointer user_data)
{
	AtroposJob *aj = user_data;
	PkBitfield filters = aj->filters;
	gchar **packages = aj->ids;
	GHashTable *installed = NULL;
	GHashTable *seen;
	GPtrArray *cached;
	gboolean want_installed;
	gboolean want_available;
	guint i;

	(void) params;
	want_installed = resolve_wants_installed (filters);
	want_available = resolve_wants_available (filters);
	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);

	if (packages == NULL || packages[0] == NULL) {
		pk_backend_job_finished (job);
		return;
	}

	cached = read_cache ();
	if (want_installed) {
		gboolean cancelled = FALSE;
		gchar *text = cached_rpm_qa (job, &cancelled);

		if (cancelled) {
			fail_job (job, PK_ERROR_ENUM_TRANSACTION_CANCELLED,
				  "Stopped before it finished. Nothing was changed.");
			if (cached != NULL)
				g_ptr_array_free (cached, TRUE);
			return;
		}
		/* If rpm failed, still answer from the update cache. */
		if (text != NULL)
			installed = parse_rpm_qa (text);
		g_free (text);
	}

	seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	for (i = 0; packages[i] != NULL; i++) {
		gchar *name = resolve_name (packages[i]);
		GSList *link;
		guint j;

		if (name == NULL)
			continue;
		if (g_hash_table_lookup (seen, name) != NULL) {
			g_free (name);
			continue;
		}
		g_hash_table_insert (seen, g_strdup (name), GINT_TO_POINTER (1));

		if (want_installed && installed != NULL) {
			for (link = g_hash_table_lookup (installed, name); link != NULL; link = link->next) {
				AtroposInstalled *pkg = link->data;

				emit_id (job, PK_INFO_ENUM_INSTALLED, name, pkg->evr, pkg->arch,
					 "installed", pkg->summary);
			}
		}
		if (want_available && cached != NULL) {
			for (j = 0; j < cached->len; j++) {
				AtroposPkg *pkg = g_ptr_array_index (cached, j);

				if (g_strcmp0 (pkg->name, name) != 0)
					continue;
				/* The dup removes it: it is no available package. */
				if (g_strcmp0 (pkg->section, "remove") == 0)
					continue;
				if (installed != NULL &&
				    installed_has_edition (g_hash_table_lookup (installed, name),
							   pkg->edition, pkg->arch))
					continue;
				emit_id (job, PK_INFO_ENUM_NORMAL, name, pkg->edition, pkg->arch,
					 pkg->repo, pkg->summary);
			}
		}
		g_free (name);
	}

	g_hash_table_destroy (seen);
	if (installed != NULL)
		g_hash_table_destroy (installed);
	if (cached != NULL)
		g_ptr_array_free (cached, TRUE);
	pk_backend_job_set_percentage (job, 100);
	pk_backend_job_finished (job);
}

void
pk_backend_resolve (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **packages)
{
	start_thread (job, resolve_thread, backend, filters, 0, packages);
}

static void
update_thread (PkBackendJob *job, GVariant *params, gpointer user_data)
{
	AtroposJob *aj = user_data;
	gchar **package_ids = aj->ids;
	AtroposRun dup;
	/* No "reboot" argument. The new snapshot stays staged until the user reboots. */
	gchar *argv[] = {
		"/usr/sbin/transactional-update", "--non-interactive", "--no-selfupdate",
		"--drop-if-no-change", "dup", NULL,
	};
	gchar *owned_id = NULL;
	const gchar *package_id = NULL;

	(void) params;
	if (package_ids != NULL && package_ids[0] != NULL)
		package_id = package_ids[0];
	else {
		owned_id = bundle_package_id ();
		package_id = owned_id;
	}

	if (atropos_reboot_pending ()) {
		finish_reboot_required (job, package_id);
		g_free (owned_id);
		return;
	}

	/*
	 * Report the row being updated. A transaction with no package
	 * signal reads as "There are no updates available" to pkcon, which
	 * also exits 5, even when the update was staged.
	 */
	pk_backend_job_package (job, PK_INFO_ENUM_UPDATING, package_id,
				"Installing the update into a new snapshot");
	/* Download and Update follow from the output. See "Update progress". */
	pk_backend_job_set_status (job, PK_STATUS_ENUM_SETUP);
	/* Before anything runs: refuse when the space is clearly too little. */
	if (!space_check (job, package_id)) {
		g_free (owned_id);
		return;
	}
	if (!run_command (job, argv, &dup, 0, package_id)) {
		fail_command (job, &dup);
		atropos_run_clear (&dup);
		g_free (owned_id);
		return;
	}
	/*
	 * transactional-update writes /run/reboot-needed when the new snapshot
	 * is the default. Either that file or the C-locale success line means
	 * the update is staged. Nothing here calls reboot.
	 */
	if (atropos_reboot_pending () ||
	    (dup.output != NULL && strstr (dup.output, "New default snapshot") != NULL)) {
		finish_reboot_required (job, package_id);
	} else {
		/*
		 * --drop-if-no-change: zypper had nothing to do, and tukit
		 * discarded the empty snapshot. The row is done and nothing
		 * waits for a restart.
		 */
		pk_backend_job_set_item_progress (job, package_id, PK_STATUS_ENUM_FINISHED, 100);
		pk_backend_job_set_status (job, PK_STATUS_ENUM_FINISHED);
		pk_backend_job_finished (job);
	}
	g_free (owned_id);
	atropos_run_clear (&dup);
}

void
pk_backend_update_packages (PkBackend *backend, PkBackendJob *job, PkBitfield transaction_flags, gchar **package_ids)
{
	/* Discover's simulate call finishes with no packages; the next call is the real dup. */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_SIMULATE)) {
		pk_backend_job_set_status (job, PK_STATUS_ENUM_FINISHED);
		pk_backend_job_finished (job);
		return;
	}
	/*
	 * PackageKit asks no password for only-download (it expects nothing
	 * to be installed), but here every update is a new snapshot built as
	 * root. Discover sets the flag only for offline updates, which are
	 * locked off.
	 */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD)) {
		fail_job (job, PK_ERROR_ENUM_NOT_SUPPORTED,
			  "AtropOS cannot download system updates without installing them. "
			  "Use Update All in Discover instead.");
		return;
	}
	start_thread (job, update_thread, backend, 0, transaction_flags, package_ids);
}

void
pk_backend_install_packages (PkBackend *backend, PkBackendJob *job, PkBitfield transaction_flags, gchar **package_ids)
{
	(void) backend;
	(void) transaction_flags;
	(void) package_ids;
	fail_job (job, PK_ERROR_ENUM_NOT_SUPPORTED,
		  "AtropOS installs apps from Flathub: find the app in Discover. "
		  "System packages are not installed one by one.");
}

void
pk_backend_remove_packages (PkBackend *backend, PkBackendJob *job, PkBitfield transaction_flags, gchar **package_ids, gboolean allow_deps, gboolean autoremove)
{
	(void) backend;
	(void) transaction_flags;
	(void) package_ids;
	(void) allow_deps;
	(void) autoremove;
	fail_job (job, PK_ERROR_ENUM_NOT_SUPPORTED,
		  "This is part of the AtropOS system and cannot be removed.");
}

#ifdef ATROPOS_PK_TEST
/*
 * packagekitd provides these. The test build records what the backend
 * sends. test_reset () clears everything.
 */
static guint test_finished;
static guint test_restart;
static guint test_threads;
static guint test_packages;
static gchar *test_package_id;		/* the last Package signal */
static gchar *test_package_summary;
static gchar *test_details_id;		/* the last Details signal */
static gchar *test_details_summary;
static gchar *test_details_text;
static gchar *test_details_license;
static gchar *test_details_url;
static gulong test_details_size;
static gchar *test_update_text;		/* the last UpdateDetail signal */
static gchar *test_update_changelog;
static guint test_uid;
static gboolean test_cancelled;		/* Cancel pressed */
static guint test_cancel_at_item;	/* > 0: Cancel once the row reaches this */
static gint64 test_cancel_at_us;	/* > 0: Cancel from this monotonic time */
static PkErrorEnum test_error_code;
static gchar *test_error_text;
static guint test_error_calls;
static void
test_set (gchar **slot, const gchar *value)
{
	g_free (*slot);
	*slot = g_strdup (value);
}
void pk_backend_job_finished (PkBackendJob *job) { (void) job; test_finished++; }
static PkExitEnum test_exit;
void pk_backend_job_set_exit_code (PkBackendJob *job, PkExitEnum exit_enum) { (void) job; if (test_exit == PK_EXIT_ENUM_UNKNOWN) test_exit = exit_enum; }
PkExitEnum pk_backend_job_get_exit_code (PkBackendJob *job) { (void) job; return test_exit; }
void
pk_backend_job_package (PkBackendJob *job, PkInfoEnum info, const gchar *package_id, const gchar *summary)
{
	(void) job;
	(void) info;
	test_packages++;
	test_set (&test_package_id, package_id);
	test_set (&test_package_summary, summary);
}
void
pk_backend_job_details (PkBackendJob *job, const gchar *package_id, const gchar *summary, const gchar *license, PkGroupEnum group, const gchar *description, const gchar *url, gulong size, guint64 download_size)
{
	(void) job; (void) group; (void) download_size;
	test_set (&test_details_id, package_id);
	test_set (&test_details_summary, summary);
	test_set (&test_details_text, description);
	test_set (&test_details_license, license);
	test_set (&test_details_url, url);
	test_details_size = size;
}
void
pk_backend_job_update_detail (PkBackendJob *job, const gchar *package_id, gchar **updates, gchar **obsoletes, gchar **vendor_urls, gchar **bugzilla_urls, gchar **cve_urls, PkRestartEnum restart, const gchar *update_text, const gchar *changelog, PkUpdateStateEnum state, const gchar *issued, const gchar *updated)
{
	(void) job; (void) package_id; (void) updates; (void) obsoletes; (void) vendor_urls; (void) bugzilla_urls; (void) cve_urls; (void) restart; (void) state; (void) issued; (void) updated;
	test_set (&test_update_text, update_text);
	test_set (&test_update_changelog, changelog);
}
void pk_backend_job_require_restart (PkBackendJob *job, PkRestartEnum restart, const gchar *package_id) { (void) job; (void) restart; (void) package_id; test_restart++; }
guint pk_backend_job_get_uid (PkBackendJob *job) { (void) job; return test_uid; }
void pk_backend_job_error_code (PkBackendJob *job, PkErrorEnum code, const gchar *details, ...)
{
	va_list args;

	(void) job;
	test_error_code = code;
	test_error_calls++;
	g_free (test_error_text);
	va_start (args, details);
	test_error_text = g_strdup_vprintf (details, args);
	va_end (args);
}
static gboolean test_allow_cancel = TRUE;
static PkStatusEnum test_status;
static guint test_percentage = ATROPOS_PERCENTAGE_INVALID;
static guint test_percentage_refused;	/* drops PackageKit would refuse */
static gint test_discover = -1;		/* Discover's update bar, -1 before any value */
static guint test_discover_drops;
static guint test_item;
static PkStatusEnum test_item_status;
static guint test_item_calls;
void pk_backend_job_set_status (PkBackendJob *job, PkStatusEnum status) { (void) job; test_status = status; }
void pk_backend_job_set_allow_cancel (PkBackendJob *job, gboolean allow_cancel) { (void) job; test_allow_cancel = allow_cancel; }
/*
 * PackageKit 1.4 refuses a drop unless the last value was 100 or 101.
 * Discover 6.8 ignores values over 100 and reads the rest by status
 * (percentageWithStatus in PackageKitUpdater.cpp).
 */
void
pk_backend_job_set_percentage (PkBackendJob *job, guint percentage)
{
	gint shown = -1;

	(void) job;
	if (percentage == test_percentage)
		return;
	if (percentage < 100 && test_percentage < 100 && percentage < test_percentage) {
		test_percentage_refused++;
		return;
	}
	test_percentage = percentage;
	if (percentage > 100)
		return;
	if (test_status == PK_STATUS_ENUM_DOWNLOAD)
		shown = percentage / 2;
	else if (test_status == PK_STATUS_ENUM_UPDATE || test_status == PK_STATUS_ENUM_INSTALL)
		shown = (100 + percentage) / 2;
	if (shown < 0)
		return;
	if (shown < test_discover)
		test_discover_drops++;
	test_discover = shown;
}
void
pk_backend_job_set_item_progress (PkBackendJob *job, const gchar *package_id, PkStatusEnum status, guint percentage)
{
	(void) job;
	if (package_id == NULL || percentage > 100 || percentage < test_item)
		test_discover_drops++;
	test_item = percentage;
	test_item_status = status;
	test_item_calls++;
	if (test_cancel_at_item > 0 && percentage >= test_cancel_at_item)
		test_cancelled = TRUE;
}
gboolean pk_backend_job_thread_create (PkBackendJob *job, PkBackendJobThreadFunc func, gpointer user_data, GDestroyNotify destroy_func) { test_threads++; func (job, NULL, user_data); if (destroy_func != NULL) destroy_func (user_data); return TRUE; }
static gboolean test_online = TRUE;
gboolean pk_backend_is_online (PkBackend *backend) { (void) backend; return test_online; }
gboolean
pk_backend_job_is_cancelled (PkBackendJob *job)
{
	(void) job;
	if (test_cancel_at_us > 0 && g_get_monotonic_time () >= test_cancel_at_us)
		test_cancelled = TRUE;
	return test_cancelled;
}

/* Clears every recorded value and the cancel triggers. */
static void
test_reset (void)
{
	test_finished = test_restart = test_threads = test_packages = 0;
	g_clear_pointer (&test_package_id, g_free);
	g_clear_pointer (&test_package_summary, g_free);
	g_clear_pointer (&test_details_id, g_free);
	g_clear_pointer (&test_details_summary, g_free);
	g_clear_pointer (&test_details_text, g_free);
	g_clear_pointer (&test_details_license, g_free);
	g_clear_pointer (&test_details_url, g_free);
	test_details_size = 0;
	g_clear_pointer (&test_update_text, g_free);
	g_clear_pointer (&test_update_changelog, g_free);
	test_uid = 0;
	test_cancelled = FALSE;
	test_cancel_at_item = 0;
	test_cancel_at_us = 0;
	test_error_code = PK_ERROR_ENUM_UNKNOWN;
	g_clear_pointer (&test_error_text, g_free);
	test_error_calls = 0;
	test_exit = PK_EXIT_ENUM_UNKNOWN;
	test_allow_cancel = TRUE;
	test_status = PK_STATUS_ENUM_UNKNOWN;
	test_percentage = ATROPOS_PERCENTAGE_INVALID;
	test_percentage_refused = 0;
	test_discover = -1;
	test_discover_drops = 0;
	test_item = 0;
	test_item_status = PK_STATUS_ENUM_UNKNOWN;
	test_item_calls = 0;
	test_online = TRUE;
}

/*
 * A folder of stand-ins for the seam. test_root_new () makes it and points
 * atropos_test_root at it; test_standin () writes an executable script at
 * a real path below it ("/usr/bin/zypper"); test_root_free () removes it
 * and turns the seam off.
 */
static gchar *
test_root_new (void)
{
	g_free (atropos_test_root);
	atropos_test_root = g_dir_make_tmp ("atropos-pk-test-XXXXXX", NULL);
	return atropos_test_root;
}

static gboolean
test_write (const gchar *path, const gchar *text, gint mode)
{
	const gchar *full = atropos_path (path);
	gchar *dir = g_path_get_dirname (full);
	gboolean ok = g_mkdir_with_parents (dir, 0755) == 0 &&
		g_file_set_contents (full, text, -1, NULL) &&
		g_chmod (full, mode) == 0;

	g_free (dir);
	return ok;
}

static gboolean
test_standin (const gchar *path, const gchar *script)
{
	return test_write (path, script, 0755);
}

static void
test_rm_rf (const gchar *path)
{
	GDir *dir = g_dir_open (path, 0, NULL);
	const gchar *name;

	if (dir != NULL) {
		while ((name = g_dir_read_name (dir)) != NULL) {
			gchar *child = g_build_filename (path, name, NULL);

			if (g_file_test (child, G_FILE_TEST_IS_DIR) &&
			    !g_file_test (child, G_FILE_TEST_IS_SYMLINK))
				test_rm_rf (child);
			else
				g_unlink (child);
			g_free (child);
		}
		g_dir_close (dir);
	}
	g_rmdir (path);
}

static void
test_root_free (void)
{
	if (atropos_test_root != NULL)
		test_rm_rf (atropos_test_root);
	g_clear_pointer (&atropos_test_root, g_free);
}

/*
 * The guard. The validator and %check run this test
 * build on real systems, so no test may start a real program or reach a
 * real bus. main () calls this first.
 */
/* The guard's bus address, for both buses. Test functions restore it when they end. */
static gboolean
test_buses_reset (void)
{
	gchar *bus = g_strdup_printf ("unix:path=%s/bus", ATROPOS_TEST_NO_ROOT);

	g_setenv ("DBUS_SYSTEM_BUS_ADDRESS", bus, TRUE);
	g_setenv ("DBUS_SESSION_BUS_ADDRESS", bus, TRUE);
	g_free (bus);
	return TRUE;
}

/* The guard needs /dev/null to be a device: below it nothing can be made. */
static gboolean
test_is_device (const gchar *path)
{
	GStatBuf st;

	return g_lstat (path, &st) == 0 && S_ISCHR (st.st_mode);
}

static gboolean
test_guard (void)
{
	gchar *bus = g_strdup_printf ("unix:path=%s/bus", ATROPOS_TEST_NO_ROOT);
	gchar *true_argv[] = { "/usr/bin/true", NULL };
	gchar *bare_argv[] = { "true", NULL };
	AtroposRun run;
	GDBusConnection *conn;
	GError *error = NULL;
	gboolean ok = TRUE;

	/* First, before any probe: in a build root without /dev/null, stop. */
	if (!test_is_device ("/dev/null") || test_is_device ("/dev") || test_is_device ("/dev/null/x")) {
		g_printerr ("guard: /dev/null is not a device here; the test build refuses to run\n");
		g_free (bus);
		return FALSE;
	}
	test_buses_reset ();
	g_unsetenv ("DBUS_STARTER_ADDRESS");
	g_unsetenv ("DBUS_STARTER_BUS_TYPE");
	if (g_strcmp0 (g_getenv ("DBUS_SYSTEM_BUS_ADDRESS"), bus) != 0 ||
	    g_strcmp0 (g_getenv ("DBUS_SESSION_BUS_ADDRESS"), bus) != 0) {
		g_printerr ("guard: the buses are not the test address\n");
		ok = FALSE;
	}
	if (atropos_test_root != NULL ||
	    !g_str_has_prefix (atropos_path ("/usr/bin/true"), ATROPOS_TEST_NO_ROOT "/")) {
		g_printerr ("guard: without a test root /usr/bin/true is %s\n", atropos_path ("/usr/bin/true"));
		ok = FALSE;
	}
	/* /usr/bin/true is harmless; any real program would do. */
	if (run_command (NULL, true_argv, &run, 10, NULL) || run.error == NULL) {
		g_printerr ("guard: without a test root /usr/bin/true ran (exit %d)\n", run.exit_code);
		ok = FALSE;
	}
	atropos_run_clear (&run);
	if (run_command (NULL, bare_argv, &run, 10, NULL) || run.error == NULL) {
		g_printerr ("guard: a bare program name ran from PATH (exit %d)\n", run.exit_code);
		ok = FALSE;
	}
	atropos_run_clear (&run);
	if (test_write ("/run/atropos-pk-guard", "x", 0644)) {
		g_printerr ("guard: a test file was written without a test root\n");
		ok = FALSE;
	}
	conn = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	if (conn != NULL) {
		g_printerr ("guard: reached a system bus\n");
		g_object_unref (conn);
		ok = FALSE;
	}
	g_clear_error (&error);
	conn = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
	if (conn != NULL) {
		g_printerr ("guard: reached a session bus\n");
		g_object_unref (conn);
		ok = FALSE;
	}
	g_clear_error (&error);
	g_free (bus);
	test_reset ();
	return ok;
}

/* The test seam, download-only, the display helper and invalid UTF-8 (F1-F4). */
static gboolean
test_base (void)
{
	{
		/* F2: repository text cannot become markup in Discover. */
		gchar *shown = atropos_display_text ("<img src=\"http://127.0.0.1/b.png\"><font size=\"7\">Your system is damaged</font>", 0);

		if (strchr (shown, '<') != NULL || strstr (shown, "\u2039img") == NULL) {
			g_printerr ("display text kept markup: %s\n", shown);
			return FALSE;
		}
		g_free (shown);
	}
	{
		/* F3: invalid UTF-8 and control characters. */
		gchar *shown = atropos_display_text ("caf\xe9\xff line\nnext\ttab\x01", 0);

		if (!g_utf8_validate (shown, -1, NULL) || strchr (shown, '\n') != NULL ||
		    strchr (shown, '\t') != NULL || strchr (shown, '\x01') != NULL) {
			g_printerr ("display text kept invalid bytes or control characters\n");
			return FALSE;
		}
		g_free (shown);
	}
	{
		/* The length cap cuts on a character boundary. */
		GString *big = g_string_new (NULL);
		gchar *shown;
		guint i;

		for (i = 0; i < 1000; i++)
			g_string_append (big, "\u00e4");	/* two bytes each */
		shown = atropos_display_text (big->str, ATROPOS_TEXT_MAX);
		if (strlen (shown) > ATROPOS_TEXT_MAX || !g_utf8_validate (shown, -1, NULL) ||
		    !g_str_has_suffix (shown, "\u2026")) {
			g_printerr ("display text cap failed: %zu bytes\n", strlen (shown));
			return FALSE;
		}
		g_free (shown);
		g_string_free (big, TRUE);
	}
	{
		/* atropos_field: no markup and no package-id separator. */
		gchar *field = atropos_field ("<b>evil;pkg</b>");

		if (strchr (field, '<') != NULL || strchr (field, ';') != NULL) {
			g_printerr ("atropos_field kept markup or ';': %s\n", field);
			return FALSE;
		}
		g_free (field);
	}
	{
		/* Every error text goes through the helper. */
		test_reset ();
		fail_job (NULL, PK_ERROR_ENUM_TRANSACTION_ERROR, "<a href=\"http://x\">click</a>\nline \xff");
		if (test_error_text == NULL || strchr (test_error_text, '<') != NULL ||
		    strchr (test_error_text, '\n') != NULL || !g_utf8_validate (test_error_text, -1, NULL)) {
			g_printerr ("fail_job sent markup or invalid text: %s\n", test_error_text);
			return FALSE;
		}
	}
	{
		/* Resolve's summaries from rpm -qa. */
		GHashTable *table = parse_rpm_qa ("evil\t1-1\tnoarch\t<img src=x>\n");
		GSList *hits = g_hash_table_lookup (table, "evil");
		AtroposInstalled *pkg = hits != NULL ? hits->data : NULL;

		if (pkg == NULL || strchr (pkg->summary, '<') != NULL) {
			g_printerr ("rpm summary kept markup\n");
			return FALSE;
		}
		g_hash_table_destroy (table);
	}
	{
		/* F4: the seam moves files and programs below the test root. */
		gchar *argv[] = { "/usr/bin/zypper", "hello", NULL };
		AtroposRun run;
		gboolean ok;

		if (test_root_new () == NULL) {
			g_printerr ("no test root\n");
			return FALSE;
		}
		if (atropos_reboot_pending () || g_strcmp0 (atropos_path ("relative"), "relative") != 0) {
			g_printerr ("seam: reboot pending without the file\n");
			return FALSE;
		}
		if (!test_write (ATROPOS_REBOOT_FILE, "reboot\n", 0644) || !atropos_reboot_pending ()) {
			g_printerr ("seam: reboot file not found below the root\n");
			return FALSE;
		}
		if (!test_standin ("/usr/bin/zypper", "#!/bin/sh\necho \"stand-in $*\"\n")) {
			g_printerr ("seam: could not write a stand-in\n");
			return FALSE;
		}
		ok = run_command (NULL, argv, &run, 10, NULL);
		if (!ok || run.output == NULL || strstr (run.output, "stand-in hello") == NULL) {
			g_printerr ("seam: run_command did not start the stand-in: %s\n",
				    run.error != NULL ? run.error : (run.output != NULL ? run.output : "(none)"));
			return FALSE;
		}
		atropos_run_clear (&run);
		test_root_free ();
	}
	{
		/*
		 * F1: only-download is refused before a thread starts. An empty
		 * test root makes sure nothing real could run if it were not.
		 */
		gchar *ids[] = { (gchar *) ATROPOS_BUNDLE_NAME ";pending;noarch;slowroll", NULL };

		test_root_new ();
		test_reset ();
		pk_backend_update_packages (NULL, NULL,
					    pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD), ids);
		if (test_threads != 0 || test_error_code != PK_ERROR_ENUM_NOT_SUPPORTED ||
		    test_finished != 1) {
			g_printerr ("only-download was not refused: threads %u, error %d, finished %u\n",
				    test_threads, (gint) test_error_code, test_finished);
			return FALSE;
		}
		test_root_free ();
		test_reset ();
	}
	return TRUE;
}









/*
 * Tests for the command runner and the update.
 * Use test_reset (), test_root_new () / test_standin () / test_root_free ()
 * and the recorded test_* values. Return FALSE after printing what failed.
 *
 * Every program below is a stand-in shell script below the test root.
 * run_command's waits are divided by 20 here (atropos_test_wait_divisor):
 * a check gets 0.5 s from SIGTERM to SIGKILL, the update 6 s, and the
 * drain after exit 0.25 s.
 */
#define RUNNER_ID ATROPOS_BUNDLE_NAME ";pending;noarch;slowroll"
#define RUNNER_DIVISOR 20
#define RUNNER_CHECK(cond, ...) G_STMT_START { \
	if (!(cond)) { \
		g_printerr ("runner: " __VA_ARGS__); \
		g_printerr ("\n"); \
		return FALSE; \
	} } G_STMT_END

/* update_thread's own argv, for run_command calls that test the runner alone. */
static gchar *runner_tu_argv[] = {
	"/usr/sbin/transactional-update", "--non-interactive", "--no-selfupdate",
	"--drop-if-no-change", "dup", NULL,
};

/* A new, empty test root. announce_restart must not reach a real system bus. */
static gboolean
runner_root (void)
{
	gchar *bus;

	test_root_free ();
	if (test_root_new () == NULL)
		return FALSE;
	bus = g_strdup_printf ("unix:path=%s/run/dbus/system_bus_socket", atropos_test_root);
	g_setenv ("DBUS_SYSTEM_BUS_ADDRESS", bus, TRUE);
	g_free (bus);
	return TRUE;
}

/* A stand-in /usr/sbin/transactional-update: records its arguments in $root/tu-calls, then BODY. */
static gboolean
runner_tu (const gchar *body)
{
	gchar *script = g_strconcat ("#!/bin/sh\n"
				     "root=${0%/usr/sbin/transactional-update}\n"
				     "echo \"$*\" >> \"$root/tu-calls\"\n",
				     body, NULL);
	gboolean ok = test_standin ("/usr/sbin/transactional-update", script);

	g_free (script);
	return ok;
}

/* A file below the test root, or NULL. */
static gchar *
runner_read (const gchar *path)
{
	gchar *text = NULL;

	if (!g_file_get_contents (atropos_path (path), &text, NULL, NULL))
		return NULL;
	return text;
}

static gint64
runner_ms_since (gint64 started)
{
	return (g_get_monotonic_time () - started) / 1000;
}

/* Update All on the System updates row, as Discover sends it. */
static void
runner_update (PkBitfield flags)
{
	gchar *ids[] = { (gchar *) RUNNER_ID, NULL };

	pk_backend_update_packages (NULL, NULL, flags, ids);
}

/*
 * The update of 2026-12-17 (transactional-update 6.2.1, from
 * transactional-update.log), four packages instead of 238: the summary,
 * preload, retrieve and install lines of glibc, mozilla-nspr,
 * libxkbcommon0 and xterm-resize, and the lines around them as logged.
 * The diff lines went to stderr.
 */
#define RUNNER_REPLAY_621_OUT_1 \
	"transactional-update 6.2.1 started\n" \
	"Options: --non-interactive --no-selfupdate --drop-if-no-change dup\n" \
	"Separate /var detected.\n" \
	"tukit 6.2.1 started\n" \
	"Options: --log=console --discard -c31 open\n" \
	"Using 'snapper' as snapshot manager.\n" \
	"Calling zypper --gpg-auto-import-keys --no-cd dup\n" \
	"Found plugin \"/usr/lib/tukit/plugins/10-sdbootutil.tukit\"\n" \
	"Using snapshot 31 as base for new snapshot 32.\n" \
	"Found plugin \"/usr/lib/tukit/plugins/10-sdbootutil.tukit\"\n" \
	"ID: 32\n" \
	"Found plugin \"/usr/lib/tukit/plugins/10-sdbootutil.tukit\"\n" \
	"Transaction completed.\n" \
	"tukit 6.2.1 started\n" \
	"Options: --log=console --discard callext 32 zypper -R {} --gpg-auto-import-keys --no-cd dup -y --auto-agree-with-product-licenses\n" \
	"Using 'snapper' as snapshot manager.\n" \
	"Found plugin \"/usr/lib/tukit/plugins/10-sdbootutil.tukit\"\n" \
	"Executing `zypper -R /tmp/transactional-update-s1XDjo --gpg-auto-import-keys --no-cd dup -y --auto-agree-with-product-licenses`:\n" \
	"Refreshing service 'openSUSE'.\n" \
	"Loading repository data...\n" \
	"Reading installed packages...\n" \
	"Warning: You are about to do a distribution upgrade with all enabled repositories. Make sure these repositories are compatible before you continue. See 'man zypper' for more information about this command.\n" \
	"Computing distribution upgrade...\n" \
	"\n" \
	"The following 3 packages are going to be upgraded:\n" \
	"glibc libxkbcommon0 mozilla-nspr\n" \
	"\n" \
	"The following NEW package is going to be installed:\n" \
	"xterm-resize\n" \
	"\n" \
	"3 packages to upgrade, 1 new.\n" \
	"\n" \
	"Package download size:     2.5 MiB\n" \
	"\n" \
	"Backend:  single_rpmtrans\n" \
	"Continue? [y/n/v/...? shows all options] (y): y\n" \
	"Preloading Packages [..\n" \
	"Preloading: xterm-resize-412-1.1.x86_64.rpm [done]\n" \
	".\n" \
	"Preloading: mozilla-nspr-4.40-2.2.x86_64.rpm [done]\n" \
	".\n" \
	"Preloading: libxkbcommon0-1.13.3-1.1.x86_64.rpm [done]\n" \
	".\n" \
	"Preloading: glibc-2.44-6.1.x86_64.rpm [done]\n" \
	".done]\n" \
	"Retrieving: glibc-2.44-6.1.x86_64 (update-slowroll) (1/4),   2.2 MiB\n" \
	"Retrieving: mozilla-nspr-4.40-2.2.x86_64 (update-slowroll) (2/4), 129.2 KiB\n" \
	"Retrieving: libxkbcommon0-1.13.3-1.1.x86_64 (update-slowroll) (3/4), 177.7 KiB\n" \
	"Retrieving: xterm-resize-412-1.1.x86_64 (repo-oss) (4/4),  33.8 KiB\n" \
	"Verifying [..............done]\n" \
	"Preparing [...done]\n" \
	"(1/4) Installing: glibc-2.44-6.1.x86_64 [...done]\n" \
	"(1/4) Executing postin script for: glibc-2.44-6.1.x86_64 [..done]\n" \
	"(2/4) Installing: mozilla-nspr-4.40-2.2.x86_64 [..done]\n" \
	"(2/4) Executing postin script for: mozilla-nspr-4.40-2.2.x86_64 [..done]\n" \
	"(3/4) Installing: libxkbcommon0-1.13.3-1.1.x86_64 [..done]\n" \
	"(3/4) Executing postin script for: libxkbcommon0-1.13.3-1.1.x86_64 [..done]\n" \
	"(4/4) Installing: xterm-resize-412-1.1.x86_64 [..done]\n" \
	"(4/4) Cleaning up: mozilla-nspr-4.40-2.1.x86_64 [..done]\n" \
	"(4/4) Cleaning up: libxkbcommon0-1.13.2-1.3.x86_64 [..done]\n" \
	"(4/4) Executing triggerpostun script for: systemd-262.2-2.1.x86_64 [..done]\n" \
	"Application returned with exit status 0.\n" \
	"Found plugin \"/usr/lib/tukit/plugins/10-sdbootutil.tukit\"\n" \
	"Transaction completed.\n"
#define RUNNER_REPLAY_621_ERR \
	"diff: /etc/products.d: No such file or directory\n" \
	"diff: /.snapshots/32/snapshot/etc/products.d: No such file or directory\n"
#define RUNNER_REPLAY_621_OUT_2 \
	"tukit 6.2.1 started\n" \
	"Options: --log=console --discard close 32\n" \
	"Using 'snapper' as snapshot manager.\n" \
	"Found plugin \"/usr/lib/tukit/plugins/10-sdbootutil.tukit\"\n" \
	"New default snapshot is #32 (/.snapshots/32/snapshot).\n" \
	"Found plugin \"/usr/lib/tukit/plugins/10-sdbootutil.tukit\"\n" \
	"Transaction completed.\n" \
	"\n" \
	"Warning: The following files were changed in the snapshot, but are shadowed by\n" \
	"other mounts and will not be visible to the system:\n" \
	"/.snapshots/32/snapshot/var/lib/openSUSE-build-key/imported\n" \
	"\n" \
	"Please reboot your machine to activate the changes and avoid data loss.\n" \
	"New default snapshot is #32 (/.snapshots/32/snapshot).\n" \
	"transactional-update finished\n"

/*
 * An update with nothing to do under 6.2.1 and --drop-if-no-change: the
 * same steps, zypper's "Nothing to do.", and tukit's text from
 * Transaction.cpp (closeSnapshot). The log has no such run of the dup.
 */
#define RUNNER_NOCHANGE_1 \
	"transactional-update 6.2.1 started\n" \
	"Options: --non-interactive --no-selfupdate --drop-if-no-change dup\n" \
	"Separate /var detected.\n" \
	"tukit 6.2.1 started\n" \
	"Options: --log=console --discard -c32 open\n" \
	"Using snapshot 32 as base for new snapshot 33.\n" \
	"ID: 33\n" \
	"Transaction completed.\n" \
	"tukit 6.2.1 started\n" \
	"Options: --log=console --discard callext 33 zypper -R {} --gpg-auto-import-keys --no-cd dup -y --auto-agree-with-product-licenses\n" \
	"Executing `zypper -R /tmp/transactional-update-Ab3dEf --gpg-auto-import-keys --no-cd dup -y --auto-agree-with-product-licenses`:\n" \
	"Refreshing service 'openSUSE'.\n" \
	"Loading repository data...\n" \
	"Reading installed packages...\n" \
	"Computing distribution upgrade...\n" \
	"Nothing to do.\n" \
	"Application returned with exit status 0.\n"
#define RUNNER_NOCHANGE_2 \
	"Transaction completed.\n" \
	"tukit 6.2.1 started\n" \
	"Options: --log=console --discard close 33\n" \
	"No changes to the root file system - discarding snapshot.\n" \
	"Transaction completed.\n" \
	"transactional-update finished\n"

/* The licence abort of 2026-11-05 (6.1.3, from transactional-update.log), up to and after zypper's return. */
#define RUNNER_LICENSE_1 \
	"transactional-update 6.1.3 started\n" \
	"ID: 7\n" \
	"Executing `zypper -R /tmp/transactional-update-pyoXnO --gpg-auto-import-keys --no-cd dup -y --auto-agree-with-product-licenses`:\n" \
	"Reading installed packages...\n" \
	"Computing distribution upgrade...\n" \
	"8 packages to upgrade, 3 new.\n" \
	"Continue? [y/n/v/...? shows all options] (y): y\n" \
	"Do you agree with the terms of the license? [yes/no] (no): no\n" \
	"Aborting installation due to the need for license confirmation.\n" \
	"Application returned with exit status 4.\n"
#define RUNNER_LICENSE_2 \
	"ERROR: zypper --gpg-auto-import-keys --no-cd dup on /.snapshots/7/snapshot failed with exit code 4!\n" \
	"Use '--interactive' for manual problem resolution.\n" \
	"Removing snapshot #7...\n" \
	"Discarding snapshot 7.\n" \
	"transactional-update finished\n"

/* A heredoc that prints TEXT on stdout, or on stderr. */
#define RUNNER_OUT(text) "cat <<'EOF'\n" text "EOF\n"
#define RUNNER_ERR(text) "cat >&2 <<'EOF'\n" text "EOF\n"

/* F5: exit codes and death by a signal. */
static gboolean
runner_exit_codes (void)
{
	const gint codes[] = { 0, 4, 102, 103, 106 };
	gchar *kill_argv[] = { "/usr/bin/zypper", "kill", NULL };
	AtroposRun run;
	gboolean ok;
	guint i;

	RUNNER_CHECK (runner_root () &&
		      test_standin ("/usr/bin/zypper", "#!/bin/sh\n[ \"$1\" = kill ] && kill -KILL $$\nexit \"$1\"\n"),
		      "no stand-in");
	for (i = 0; i < G_N_ELEMENTS (codes); i++) {
		gchar *code = g_strdup_printf ("%d", codes[i]);
		gchar *argv[] = { "/usr/bin/zypper", code, NULL };
		gboolean want = codes[i] == 0 || codes[i] == 102 || codes[i] == 103;

		test_reset ();
		ok = run_command (NULL, argv, &run, 10, NULL);
		RUNNER_CHECK (ok == want && run.exit_code == codes[i] && !run.cancelled && !run.timed_out,
			      "exit %d gave ok %d, exit code %d", codes[i], ok, run.exit_code);
		atropos_run_clear (&run);
		g_free (code);
	}
	test_reset ();
	ok = run_command (NULL, kill_argv, &run, 10, NULL);
	RUNNER_CHECK (!ok && run.exit_code == 128 + SIGKILL, "SIGKILL gave ok %d, exit code %d", ok, run.exit_code);
	fail_command (NULL, &run);
	RUNNER_CHECK (test_error_code == PK_ERROR_ENUM_PROCESS_KILL && test_error_calls == 1 && test_finished == 1,
		      "SIGKILL reported as %s, %u errors, finished %u",
		      pk_error_enum_to_string (test_error_code), test_error_calls, test_finished);
	atropos_run_clear (&run);
	return TRUE;
}

/* F5, F6: Cancel while zypper works, and after it returned. */
static gboolean
runner_cancel (void)
{
	AtroposRun run;
	gint64 started;
	gint64 took;
	gboolean ok;

	/* Cancel while installing: SIGTERM to the group at once, "Cancelled", one finish. */
	RUNNER_CHECK (runner_root () &&
		      runner_tu ("printf 'ID: 5\\n'\nsleep 0.2\n"
				 "printf '( 1/2) Installing: a-1-1.x86_64 [..done]\\n'\nsleep 10\n"),
		      "no stand-in");
	test_reset ();
	test_cancel_at_item = 50;
	started = g_get_monotonic_time ();
	ok = run_command (NULL, runner_tu_argv, &run, 0, RUNNER_ID);
	took = runner_ms_since (started);
	RUNNER_CHECK (!ok && run.cancelled && !run.committed && run.exit_code == 128 + SIGTERM && took < 3000,
		      "Cancel while installing: ok %d, cancelled %d, exit code %d, %lld ms",
		      ok, run.cancelled, run.exit_code, (long long) took);
	atropos_run_clear (&run);
	test_reset ();
	test_cancel_at_item = 50;
	runner_update (0);
	RUNNER_CHECK (test_error_code == PK_ERROR_ENUM_TRANSACTION_CANCELLED && test_error_calls == 1 &&
		      test_finished == 1 && test_restart == 0,
		      "Cancel while installing ended as %s, %u errors, finished %u, restart %u",
		      pk_error_enum_to_string (test_error_code), test_error_calls, test_finished, test_restart);

	/*
	 * Cancel once zypper has returned after installing is ignored, and
	 * the row reaches 100. The last line has no newline.
	 */
	RUNNER_CHECK (runner_root () &&
		      runner_tu ("printf '(1/1) Installing: a-1-1.x86_64 [..done]\\n'\n"
				 "printf 'Application returned with exit status 0.\\n'\nsleep 0.5\n"
				 "printf 'New default snapshot is #5 (/.snapshots/5/snapshot).'\n"),
		      "no stand-in");
	test_reset ();
	test_cancel_at_item = 96;
	runner_update (0);
	RUNNER_CHECK (test_cancelled && !test_allow_cancel && test_error_calls == 0 && test_finished == 1 &&
		      test_restart == 1 && test_item == 100,
		      "Cancel after zypper returned: pressed %d, allow cancel %d, %u errors, finished %u, restart %u, row %u",
		      test_cancelled, test_allow_cancel, test_error_calls, test_finished, test_restart, test_item);

	/*
	 * F6: zypper had nothing to do. Cancel while the snapshot is
	 * discarded is ignored: Cancel counts from 0.6 s, and the run still
	 * ends on its own after 1.5 s.
	 */
	RUNNER_CHECK (runner_root () &&
		      runner_tu (RUNNER_OUT (RUNNER_NOCHANGE_1) "sleep 1.5\n" RUNNER_OUT (RUNNER_NOCHANGE_2)),
		      "no stand-in");
	test_reset ();
	started = g_get_monotonic_time ();
	test_cancel_at_us = started + 600 * 1000;
	runner_update (0);
	took = runner_ms_since (started);
	RUNNER_CHECK (!test_allow_cancel && test_error_calls == 0 && test_finished == 1 &&
		      test_restart == 0 && took >= 1400,
		      "Cancel after \"Nothing to do\": allow cancel %d, %u errors (%s), finished %u, restart %u, %lld ms",
		      test_allow_cancel, test_error_calls, pk_error_enum_to_string (test_error_code),
		      test_finished, test_restart, (long long) took);

	/* F6: zypper failed while downloading. Cancel while the snapshot is removed is ignored. */
	RUNNER_CHECK (runner_root () &&
		      runner_tu (RUNNER_OUT (RUNNER_LICENSE_1) "sleep 1.5\n" RUNNER_OUT (RUNNER_LICENSE_2) "exit 1\n"),
		      "no stand-in");
	test_reset ();
	started = g_get_monotonic_time ();
	test_cancel_at_us = started + 600 * 1000;
	runner_update (0);
	took = runner_ms_since (started);
	RUNNER_CHECK (!test_allow_cancel && test_error_calls == 1 && test_finished == 1 &&
		      test_restart == 0 && test_error_code != PK_ERROR_ENUM_TRANSACTION_CANCELLED && took >= 1400,
		      "Cancel after a failed zypper: allow cancel %d, %u errors (%s), finished %u, %lld ms",
		      test_allow_cancel, test_error_calls, pk_error_enum_to_string (test_error_code),
		      test_finished, (long long) took);
	return TRUE;
}

/* F5, F7: SIGKILL after the wait, the update's long wait, and the drain. */
static gboolean
runner_kill_waits (void)
{
	gchar *zypper_argv[] = { "/usr/bin/zypper", "refresh", NULL };
	AtroposRun run;
	AtroposRun probe = { 0 };
	gchar *pid_text;
	gint64 started;
	gint64 took;
	gboolean ok;

	/* The real waits: two minutes for the update, ten seconds for a check, five to drain. */
	atropos_test_wait_divisor = 1;
	probe.item_id = RUNNER_ID;
	RUNNER_CHECK (kill_wait_us (&probe) == 120 * G_USEC_PER_SEC, "update waits %lld us before SIGKILL",
		      (long long) kill_wait_us (&probe));
	probe.item_id = NULL;
	RUNNER_CHECK (kill_wait_us (&probe) == 10 * G_USEC_PER_SEC && ATROPOS_WAIT_US (ATROPOS_DRAIN_SECS) == 5 * G_USEC_PER_SEC,
		      "check waits %lld us before SIGKILL", (long long) kill_wait_us (&probe));
	atropos_test_wait_divisor = RUNNER_DIVISOR;

	/* A check command that ignores SIGTERM is killed after its wait. */
	RUNNER_CHECK (runner_root () && test_standin ("/usr/bin/zypper", "#!/bin/sh\ntrap '' TERM\nsleep 8\n"),
		      "no stand-in");
	test_reset ();
	started = g_get_monotonic_time ();
	ok = run_command (NULL, zypper_argv, &run, 1, NULL);
	took = runner_ms_since (started);
	RUNNER_CHECK (!ok && run.timed_out && run.exit_code == 128 + SIGKILL && took >= 1300 && took < 4000,
		      "check ignoring SIGTERM: ok %d, timed out %d, exit code %d, %lld ms",
		      ok, run.timed_out, run.exit_code, (long long) took);
	atropos_run_clear (&run);

	/* F7: the update gets its long wait. This one stops 2 s after SIGTERM, on its own. */
	RUNNER_CHECK (runner_root () &&
		      runner_tu ("trap 'sleep 2; exit 3' TERM\nsleep 20 &\nprintf 'ID: 5\\n'\nwait\n"),
		      "no stand-in");
	test_reset ();
	test_cancel_at_item = 3;
	started = g_get_monotonic_time ();
	ok = run_command (NULL, runner_tu_argv, &run, 0, RUNNER_ID);
	took = runner_ms_since (started);
	RUNNER_CHECK (!ok && run.cancelled && run.exit_code == 3 && took >= 1800 && took < 5500,
		      "update stopping 2 s after SIGTERM: ok %d, cancelled %d, exit code %d (137 = killed), %lld ms",
		      ok, run.cancelled, run.exit_code, (long long) took);
	atropos_run_clear (&run);

	/* A grandchild that holds the pipes does not keep the job waiting after the drain. */
	RUNNER_CHECK (runner_root () &&
		      test_standin ("/usr/bin/zypper",
				    "#!/bin/sh\nroot=${0%/usr/bin/zypper}\nsleep 5 &\necho $! > \"$root/grandchild\"\necho started\n"),
		      "no stand-in");
	test_reset ();
	started = g_get_monotonic_time ();
	ok = run_command (NULL, zypper_argv, &run, 0, NULL);
	took = runner_ms_since (started);
	pid_text = runner_read ("/grandchild");
	if (pid_text != NULL && g_ascii_strtoll (pid_text, NULL, 10) > 1)
		kill ((pid_t) g_ascii_strtoll (pid_text, NULL, 10), SIGKILL);
	g_free (pid_text);
	RUNNER_CHECK (ok && g_strcmp0 (run.output, "started\n") == 0 && took < 3000,
		      "pipe held by a grandchild: ok %d, output \"%s\", %lld ms", ok, run.output, (long long) took);
	atropos_run_clear (&run);
	return TRUE;
}

/*
 * F8: stdout and stderr in small pieces, each with its own line buffer.
 * Progress is read from both pipes. stderr's last line has no newline,
 * and it moves the row to 96 only if the install line before it was read.
 */
static gboolean
runner_two_pipes (void)
{
	AtroposRun run;
	gboolean ok;

	RUNNER_CHECK (runner_root () &&
		      runner_tu ("printf 'ID: 5\\n'\n"
				 "printf 'Contin'\nsleep 0.2\n"
				 "printf 'Warning: something\\n' >&2\nsleep 0.2\n"
				 "printf 'ue? [y/n/v/...? shows all options] (y): y\\n'\nsleep 0.2\n"
				 "printf '( 1/2) Instal'\nsleep 0.2\n"
				 "printf 'error: half' >&2\nsleep 0.2\n"
				 "printf 'ling: a-1-1.x86_64 [..done]\\n'\nsleep 0.2\n"
				 "printf ' line\\nApplication returned with exit status 0.' >&2\n"),
		      "no stand-in");
	test_reset ();
	ok = run_command (NULL, runner_tu_argv, &run, 0, RUNNER_ID);
	RUNNER_CHECK (ok && test_item == 96 && test_item_status == PK_STATUS_ENUM_COMMIT && run.committed &&
		      run.phase == ATROPOS_PHASE_CLOSE && !test_allow_cancel,
		      "stdout and stderr pieces: ok %d, row %u, status %s, committed %d", ok, test_item,
		      pk_status_enum_to_string (test_item_status), run.committed);
	RUNNER_CHECK (g_strcmp0 (run.output, "ID: 5\nContinue? [y/n/v/...? shows all options] (y): y\n"
				 "( 1/2) Installing: a-1-1.x86_64 [..done]\n") == 0 &&
		      g_strcmp0 (run.stderr_text, "Warning: something\nerror: half line\n"
				 "Application returned with exit status 0.") == 0,
		      "pipes mixed: stdout \"%s\", stderr \"%s\"", run.output, run.stderr_text);
	atropos_run_clear (&run);
	return TRUE;
}

/* F6, F10: progress fixtures that the 2026-11-21 replay in main() does not cover. */
static gboolean
runner_progress (void)
{
	AtroposRun run;
	GString *line = g_string_new (NULL);

	/*
	 * One package more in the summary than preload lines: the download
	 * ends at 36, the job percentage at 72, and installing must start
	 * from 101 or PackageKit refuses the drop to 30.
	 */
	test_reset ();
	memset (&run, 0, sizeof run);
	run.item_id = RUNNER_ID;
	advance (NULL, &run, 1);
	note_output (NULL, &run, line, "ID: 5\nExecuting `zypper -R /tmp/x dup`:\nReading installed packages...\n"
		     "Computing distribution upgrade...\n3 packages to upgrade.\n"
		     "Continue? [y/n/v/...? shows all options] (y): y\n"
		     "Preloading: a-1-1.x86_64.rpm [done]\nPreloading: b-1-1.x86_64.rpm [done]\n", FALSE);
	RUNNER_CHECK (test_item == 36 && test_percentage == 72 && test_discover == 36,
		      "short download: row %u, percentage %u, bar %d", test_item, test_percentage, test_discover);
	note_output (NULL, &run, line, "( 1/3) Installing: a-1-1.x86_64 [..done]\n", FALSE);
	RUNNER_CHECK (test_percentage_refused == 0 && test_discover_drops == 0 && test_item == 65 &&
		      test_percentage == 30 && test_discover == 65,
		      "install after a short download: refused %u, drops %u, row %u, percentage %u, bar %d",
		      test_percentage_refused, test_discover_drops, test_item, test_percentage, test_discover);

	/* A repeated "[done]" counts past the summary, and the row stops at 50. */
	test_reset ();
	memset (&run, 0, sizeof run);
	run.item_id = RUNNER_ID;
	advance (NULL, &run, 1);
	note_output (NULL, &run, line, "2 packages to upgrade.\nContinue? [y/n/v/...? shows all options] (y): y\n"
		     "Preloading: a-1-1.x86_64.rpm [done]\nPreloading: a-1-1.x86_64.rpm [done]\n"
		     "Preloading: b-1-1.x86_64.rpm [done]\n", FALSE);
	RUNNER_CHECK (run.preloaded == 3 && test_item == 50 && test_item_status == PK_STATUS_ENUM_DOWNLOAD &&
		      test_discover_drops == 0,
		      "repeated [done]: preloaded %u, row %u, status %s", run.preloaded, test_item,
		      pk_status_enum_to_string (test_item_status));

	/* The last line without a newline counts once run_command flushes. */
	note_output (NULL, &run, line, "(1/2) Installing: a-1-1.x86_64 [..done]\n(2/2) Installing: b-1-1.x86_64 [..done]\n"
		     "Application returned with exit status 0.\nNew default snapshot is #5 (/.snapshots/5/snapshot).", FALSE);
	RUNNER_CHECK (test_item == 96 && run.committed && !test_allow_cancel, "before the flush: row %u", test_item);
	note_output (NULL, &run, line, NULL, TRUE);
	RUNNER_CHECK (test_item == 100 && line->len == 0, "after the flush: row %u", test_item);

	/* F6: zypper returned without installing: Cancel goes off, the row stays. */
	test_reset ();
	memset (&run, 0, sizeof run);
	run.item_id = RUNNER_ID;
	advance (NULL, &run, 1);
	note_output (NULL, &run, line, "ID: 5\nComputing distribution upgrade...\nNothing to do.\n", FALSE);
	RUNNER_CHECK (!run.committed && test_allow_cancel && test_item == 7, "nothing to do: committed early");
	note_output (NULL, &run, line, "Application returned with exit status 0.\n", FALSE);
	RUNNER_CHECK (run.committed && !test_allow_cancel && run.phase == ATROPOS_PHASE_CLOSE && test_item == 7 &&
		      test_status == PK_STATUS_ENUM_COMMIT,
		      "nothing to do: committed %d, allow cancel %d, row %u", run.committed, test_allow_cancel, test_item);

	test_reset ();
	memset (&run, 0, sizeof run);
	run.item_id = RUNNER_ID;
	advance (NULL, &run, 1);
	note_output (NULL, &run, line, RUNNER_LICENSE_1, FALSE);
	RUNNER_CHECK (run.committed && !test_allow_cancel && test_item == 10,
		      "failed while downloading: committed %d, allow cancel %d, row %u",
		      run.committed, test_allow_cancel, test_item);
	g_string_free (line, TRUE);
	return TRUE;
}

/* F9, F16, F21: update_thread through the seam. */
static gboolean
runner_update_thread (void)
{
	gchar *calls;

	/* A snapshot already waits: no command, a restart, one finish. */
	RUNNER_CHECK (runner_root () && runner_tu ("exit 0\n") && test_write (ATROPOS_REBOOT_FILE, "reboot\n", 0644),
		      "no stand-in");
	test_reset ();
	runner_update (0);
	calls = runner_read ("/tu-calls");
	RUNNER_CHECK (calls == NULL && test_threads == 1 && test_restart == 1 && test_finished == 1 &&
		      test_error_calls == 0 && test_status == PK_STATUS_ENUM_FINISHED,
		      "reboot pending: ran \"%s\", restart %u, finished %u, %u errors",
		      calls != NULL ? calls : "", test_restart, test_finished, test_error_calls);

	/*
	 * The 6.2.1 replay. transactional-update writes /run/reboot-needed;
	 * a second run without it finds the "New default snapshot" line.
	 */
	for (guint with_file = 0; with_file < 2; with_file++) {
		RUNNER_CHECK (runner_root () &&
			      runner_tu (RUNNER_OUT (RUNNER_REPLAY_621_OUT_1) RUNNER_ERR (RUNNER_REPLAY_621_ERR)
					 RUNNER_OUT (RUNNER_REPLAY_621_OUT_2)
					 "[ \"$WITH_FILE\" = 1 ] && mkdir -p \"$root/run\" && printf reboot > \"$root/run/reboot-needed\"\n"
					 "exit 0\n"),
			      "no stand-in");
		g_setenv ("WITH_FILE", with_file ? "1" : "0", TRUE);
		test_reset ();
		runner_update (0);
		g_unsetenv ("WITH_FILE");
		calls = runner_read ("/tu-calls");
		RUNNER_CHECK (g_strcmp0 (calls, "--non-interactive --no-selfupdate --drop-if-no-change dup\n") == 0 &&
			      atropos_reboot_pending () == (with_file == 1),
			      "replay ran \"%s\"", calls != NULL ? calls : "(nothing)");
		g_free (calls);
		RUNNER_CHECK (test_finished == 1 && test_error_calls == 0 && test_restart == 1 && test_item == 100 &&
			      test_discover == 95 && test_percentage_refused == 0 && test_discover_drops == 0 &&
			      test_packages == 1 && g_strcmp0 (test_package_id, RUNNER_ID) == 0 &&
			      test_status == PK_STATUS_ENUM_FINISHED,
			      "6.2.1 replay (reboot file %u): finished %u, %u errors, restart %u, row %u, bar %d, refused %u, drops %u, packages %u",
			      with_file, test_finished, test_error_calls, test_restart, test_item, test_discover,
			      test_percentage_refused, test_discover_drops, test_packages);
	}

	/* F9: exit 0 and no new snapshot. The row is done, nothing waits. */
	RUNNER_CHECK (runner_root () && runner_tu (RUNNER_OUT (RUNNER_NOCHANGE_1 RUNNER_NOCHANGE_2) "exit 0\n"),
		      "no stand-in");
	test_reset ();
	runner_update (0);
	RUNNER_CHECK (test_finished == 1 && test_error_calls == 0 && test_restart == 0 && test_item == 100 &&
		      test_item_status == PK_STATUS_ENUM_FINISHED && test_status == PK_STATUS_ENUM_FINISHED &&
		      test_discover_drops == 0,
		      "no change: finished %u, %u errors, restart %u, row %u (%s), status %s",
		      test_finished, test_error_calls, test_restart, test_item,
		      pk_status_enum_to_string (test_item_status), pk_status_enum_to_string (test_status));

	/* A failed update fails once and finishes once. */
	RUNNER_CHECK (runner_root () &&
		      runner_tu (RUNNER_OUT ("ID: 34\nExecuting `zypper -R /tmp/x dup`:\n"
					     "Problem occurred during or after installation or removal of packages:\n"
					     "Application returned with exit status 8.\n"
					     "ERROR: zypper dup on /.snapshots/34/snapshot failed with exit code 8!\n"
					     "Discarding snapshot 34.\ntransactional-update finished\n") "exit 1\n"),
		      "no stand-in");
	test_reset ();
	runner_update (0);
	RUNNER_CHECK (test_finished == 1 && test_error_calls == 1 && test_restart == 0 && test_item != 100 &&
		      test_error_code != PK_ERROR_ENUM_TRANSACTION_CANCELLED,
		      "failed update: finished %u, %u errors (%s), restart %u, row %u",
		      test_finished, test_error_calls, pk_error_enum_to_string (test_error_code), test_restart, test_item);

	/* F21: simulate finishes at once, in status FINISHED, and runs nothing. */
	RUNNER_CHECK (runner_root (), "no test root");
	test_reset ();
	runner_update (pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE));
	RUNNER_CHECK (test_threads == 0 && test_finished == 1 && test_error_calls == 0 && test_packages == 0 &&
		      test_status == PK_STATUS_ENUM_FINISHED,
		      "simulate: threads %u, finished %u, %u errors, status %s",
		      test_threads, test_finished, test_error_calls, pk_status_enum_to_string (test_status));
	return TRUE;
}

/* STREAM's text after INPUT, given in pieces of STEP bytes. */
static gchar *
runner_stream (gsize head, gsize tail, const gchar *input, gsize step)
{
	AtroposStream s;
	gsize len = strlen (input);
	gsize at;

	stream_init (&s, head, tail);
	for (at = 0; at < len; at += step)
		stream_add (&s, input + at, MIN (step, len - at));
	return stream_finish (&s);
}

/* What the stream keeps: head and tail at line ends, one cut line, and the XML form (no tail). */
static gboolean
runner_stream_cuts (void)
{
	static const struct {
		gsize head, tail, step;
		const gchar *input;
		const gchar *kept;
	} cases[] = {
		/* fits: whole, without a cut line */
		{ 16, 32, 7, "line1\nline2\nno newline", "line1\nline2\nno newline" },
		{ 16, 32, 5, "aaaa\nbbbb\ncccc\ndddd\neeee\nffff\ngggg\nhhhh\niiii\n",
		  "aaaa\nbbbb\ncccc\ndddd\neeee\nffff\ngggg\nhhhh\niiii\n" },
		/* the head ends at its last newline, the tail starts after its first */
		{ 16, 32, 7, "aaaa\nbbbb\ncccc\ndddd\neeee\nffff\ngggg\nhhhh\niiii\njjjj\n",
		  "aaaa\nbbbb\ncccc\n[atropos-packagekit left out 5 bytes of output here]\n"
		  "eeee\nffff\ngggg\nhhhh\niiii\njjjj\n" },
		/* a tail that starts at a line start keeps that line */
		{ 15, 30, 3, "aaaa\nbbbb\ncccc\ndddd\neeee\nffff\ngggg\nhhhh\niiii\njjjj\n",
		  "aaaa\nbbbb\ncccc\n[atropos-packagekit left out 5 bytes of output here]\n"
		  "eeee\nffff\ngggg\nhhhh\niiii\njjjj\n" },
		/* no newline in the head, none in the tail */
		{ 16, 32, 7, "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\nend\n",
		  "[atropos-packagekit left out 63 bytes of output here]\nend\n" },
		{ 16, 32, 7, "abc\nxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx",
		  "abc\n[atropos-packagekit left out 72 bytes of output here]\n" },
		/* the dry run's form: the head alone, a cut line at its end */
		{ 16, 0, 7, "<a>\n<b>\n<c>\n<d>\n", "<a>\n<b>\n<c>\n<d>\n" },
		{ 16, 0, 7, "<a>\n<b>\n<c>\n<d>\n<e>\n</s>\n",
		  "<a>\n<b>\n<c>\n<d>\n[atropos-packagekit left out 9 bytes of output here]\n" },
		{ 16, 0, 3, "<a>\n<b>\n<c>\n<dd>\n<e>\n",
		  "<a>\n<b>\n<c>\n[atropos-packagekit left out 9 bytes of output here]\n" },
	};
	GString *lines = g_string_new (NULL);
	GString *want = g_string_new (NULL);
	gchar *kept;
	guint i;

	for (i = 0; i < G_N_ELEMENTS (cases); i++) {
		kept = runner_stream (cases[i].head, cases[i].tail, cases[i].input, cases[i].step);
		RUNNER_CHECK (g_strcmp0 (kept, cases[i].kept) == 0, "stream case %u kept \"%s\"", i, kept);
		g_free (kept);
	}
	/* Many cuts back of the tail, in pieces that do not meet the lines. */
	for (i = 0; i < 1000; i++)
		g_string_append_printf (lines, "%03u\n", i % 1000);
	g_string_append (want, "000\n001\n002\n003\n[atropos-packagekit left out 3952 bytes of output here]\n");
	for (i = 992; i < 1000; i++)
		g_string_append_printf (want, "%03u\n", i);
	for (gsize step = 1; step <= 13; step += 3) {
		kept = runner_stream (16, 32, lines->str, step);
		RUNNER_CHECK (g_strcmp0 (kept, want->str) == 0, "1000 lines in pieces of %zu kept \"%s\"", step, kept);
		g_free (kept);
	}
	g_string_free (lines, TRUE);
	g_string_free (want, TRUE);
	/* The real limits. */
	RUNNER_CHECK (ATROPOS_OUTPUT_HEAD == 64 * 1024 && ATROPOS_OUTPUT_TAIL == 256 * 1024 &&
		      ATROPOS_XML_MAX == 16 * 1024 * 1024 && ATROPOS_LINE_MAX == 4096,
		      "the output limits changed");
	return TRUE;
}

/* note_output keeps at most ATROPOS_LINE_MAX bytes of a line, however long it is. */
static gboolean
runner_line_cap (void)
{
	GString *line = g_string_new (NULL);
	gchar chunk[4096];
	AtroposRun run;
	guint i;

	memset (&run, 0, sizeof run);
	run.item_id = RUNNER_ID;
	memset (chunk, 'x', sizeof chunk - 1);
	chunk[sizeof chunk - 1] = '\0';
	test_reset ();
	/* 8 MB without a newline. */
	for (i = 0; i < 2049; i++) {
		note_output (NULL, &run, line, chunk, FALSE);
		RUNNER_CHECK (line->len <= ATROPOS_LINE_MAX, "line buffer at %zu bytes after %u pieces", line->len, i + 1);
	}
	RUNNER_CHECK (line->len == ATROPOS_LINE_MAX, "line buffer at %zu bytes", line->len);
	/* The line ends; the next one starts empty and is read as before. */
	note_output (NULL, &run, line, "xyz\nID: 5\n( 1/2) Installing: a-1-1.x86_64 [..done]\npart", FALSE);
	RUNNER_CHECK (g_strcmp0 (line->str, "part") == 0 && test_item == 72 && test_status == PK_STATUS_ENUM_UPDATE,
		      "after the long line: buffer \"%s\", row %u", line->str, test_item);
	note_output (NULL, &run, line, NULL, TRUE);
	RUNNER_CHECK (line->len == 0, "flush left %zu bytes", line->len);
	g_string_free (line, TRUE);
	return TRUE;
}

/*
 * Once Cancel counts, the output read while the run stops sends no status
 * and no progress; PackageKit shows its own Cancel status. After zypper has
 * returned, Cancel is ignored and the update goes on.
 */
static gboolean
runner_cancel_status (void)
{
	GString *line = g_string_new (NULL);
	AtroposRun run;
	guint calls;

	test_reset ();
	memset (&run, 0, sizeof run);
	run.item_id = RUNNER_ID;
	advance (NULL, &run, 1);
	note_output (NULL, &run, line, "ID: 5\n", FALSE);
	test_cancelled = TRUE;
	test_status = PK_STATUS_ENUM_CANCEL;
	calls = test_item_calls;
	note_output (NULL, &run, line, "Executing `zypper -R /tmp/x dup`:\nReading installed packages...\n"
		     "Computing distribution upgrade...\n2 packages to upgrade.\n"
		     "Continue? [y/n/v/...? shows all options] (y): y\n"
		     "Retrieving: a-1-1.x86_64 (repo-oss) (1/2), 1 KiB\n"
		     "( 1/2) Installing: a-1-1.x86_64 [..done]\n", FALSE);
	RUNNER_CHECK (test_status == PK_STATUS_ENUM_CANCEL && test_item_calls == calls && test_item == 3 &&
		      test_percentage == 6 && run.phase == ATROPOS_PHASE_PREPARE,
		      "after Cancel: status %s, %u progress calls, row %u, percentage %u",
		      pk_status_enum_to_string (test_status), test_item_calls - calls, test_item, test_percentage);
	/* zypper returned before run_command stopped it: Cancel no longer counts. */
	note_output (NULL, &run, line, "Application returned with exit status 0.\n"
		     "New default snapshot is #5 (/.snapshots/5/snapshot).\n", FALSE);
	RUNNER_CHECK (run.committed && test_status == PK_STATUS_ENUM_COMMIT && !test_allow_cancel,
		      "after the commit: status %s", pk_status_enum_to_string (test_status));
	g_string_free (line, TRUE);

	/* The whole update: Cancel while installing; what t-u prints while it stops changes nothing. */
	RUNNER_CHECK (runner_root () &&
		      runner_tu ("trap 'printf \"( 2/2) Installing: b-1-1.x86_64 [..done]\\n"
				 "Application returned with exit status 143.\\n\"; exit 143' TERM\n"
				 "printf 'ID: 5\\n'\nsleep 0.2\n"
				 "printf '( 1/2) Installing: a-1-1.x86_64 [..done]\\n'\nsleep 10 &\nwait\n"),
		      "no stand-in");
	test_reset ();
	test_cancel_at_item = 50;
	runner_update (0);
	RUNNER_CHECK (test_error_code == PK_ERROR_ENUM_TRANSACTION_CANCELLED && test_error_calls == 1 &&
		      test_finished == 1 && test_status == PK_STATUS_ENUM_UPDATE && test_item == 72 &&
		      test_item_status == PK_STATUS_ENUM_UPDATE,
		      "Cancel while installing: %s, status %s, row %u (%s)", pk_error_enum_to_string (test_error_code),
		      pk_status_enum_to_string (test_status), test_item, pk_status_enum_to_string (test_item_status));
	return TRUE;
}

/* A stand-in zypper that prints $root/zypper.out and exits 0; "refresh" prints nothing. */
static gboolean
runner_zypper_cat (void)
{
	return test_standin ("/usr/bin/zypper",
			     "#!/bin/sh\nroot=${0%/usr/bin/zypper}\necho \"$*\" >> \"$root/zypper-calls\"\n"
			     "case \" $* \" in *\" refresh \"*) exit 0 ;; esac\n"
			     "cat \"$root/zypper.out\"\n");
}

/* A dry run of at least AT_LEAST bytes in zypper's layout, one description per package. */
static GString *
runner_dry_run (gsize at_least, guint *packages)
{
	GString *xml = g_string_new ("<?xml version='1.0'?>\n<stream>\n"
				     "<message type=\"info\">Computing distribution upgrade...</message>\n"
				     "<install-summary download-size=\"104857600\" space-usage-diff=\"0\" "
				     "space-usage-installed=\"209715200\" space-usage-removed=\"0\" "
				     "packages-to-change=\"0\" need-restart=\"0\" need-reboot=\"0\">\n<to-upgrade>\n");
	guint n = 0;

	while (xml->len < at_least) {
		g_string_append_printf (xml, "<solvable type=\"package\" name=\"pkg%06u\" edition=\"1.1-1.1\" "
					"arch=\"x86_64\" repository=\"repo-oss\" edition-old=\"1.0-1.1\" "
					"arch-old=\"x86_64\" summary=\"Test package %u\">\n<description>Test package %u "
					"does what its summary says. This description is as long as a typical one in "
					"the Slowroll repositories, so that the document grows like a real dry run of "
					"a full rebuild.</description></solvable>\n", n, n, n);
		n++;
	}
	g_string_append (xml, "</to-upgrade>\n</install-summary>\n</stream>\n");
	*packages = n;
	return xml;
}

/*
 * The output cap through run_command with the real limits: the dry run's
 * stdout whole (1 MiB), the same bytes cut on any other stream, a dry run
 * over ATROPOS_XML_MAX cut to its start, and 8 MB without a newline.
 */
static gboolean
runner_big_output (void)
{
	gchar *dry_argv[] = {
		"/usr/bin/zypper", "--xmlout", "--non-interactive", "--no-cd", "dup", "--dry-run", "-y",
		"--auto-agree-with-product-licenses", NULL,
	};
	gchar *plain_argv[] = { "/usr/bin/zypper", "--non-interactive", "dup", NULL };
	AtroposRun run;
	GString *xml;
	GString *noline;
	GPtrArray *pkgs;
	gchar *parse_error = NULL;
	gchar *want;
	guint64 size = 0;
	guint packages = 0;
	gboolean ok;

	RUNNER_CHECK (runner_root () && runner_zypper_cat (), "no stand-in");
	xml = runner_dry_run (1024 * 1024, &packages);
	RUNNER_CHECK (test_write ("/zypper.out", xml->str, 0644), "no dry run file");
	test_reset ();
	ok = run_command (NULL, dry_argv, &run, 10, NULL);
	RUNNER_CHECK (ok && g_strcmp0 (run.output, xml->str) == 0, "the 1 MiB dry run was not kept whole: %zu of %zu bytes",
		      run.output != NULL ? strlen (run.output) : 0, xml->len);
	pkgs = parse_zypper_xml (run.output, &parse_error, &size);
	RUNNER_CHECK (pkgs != NULL && pkgs->len == packages && parse_error == NULL && size == 104857600,
		      "1 MiB dry run: %u of %u packages (%s)", pkgs != NULL ? pkgs->len : 0, packages,
		      parse_error != NULL ? parse_error : "no error");
	g_ptr_array_free (pkgs, TRUE);
	atropos_run_clear (&run);
	/* Without --xmlout the same bytes are cut, and would not parse. */
	ok = run_command (NULL, plain_argv, &run, 10, NULL);
	RUNNER_CHECK (ok && strlen (run.output) <= ATROPOS_OUTPUT_HEAD + ATROPOS_OUTPUT_TAIL + ATROPOS_CUT_ROOM &&
		      strstr (run.output, "\n" ATROPOS_CUT_HEAD) != NULL && g_str_has_suffix (run.output, "</stream>\n"),
		      "other stdout: %zu bytes kept", strlen (run.output));
	atropos_run_clear (&run);
	g_string_free (xml, TRUE);

	/* Over ATROPOS_XML_MAX: the start and a cut line, so the parser rejects it. */
	xml = runner_dry_run (ATROPOS_XML_MAX + 1024, &packages);
	RUNNER_CHECK (test_write ("/zypper.out", xml->str, 0644), "no dry run file");
	ok = run_command (NULL, dry_argv, &run, 10, NULL);
	RUNNER_CHECK (ok && strlen (run.output) <= ATROPOS_XML_MAX && strncmp (run.output, xml->str, 1000) == 0 &&
		      g_str_has_suffix (run.output, " bytes of output here]\n") &&
		      strstr (run.output, ">\n" ATROPOS_CUT_HEAD) != NULL,
		      "dry run over the limit: %zu bytes kept", strlen (run.output));
	pkgs = parse_zypper_xml (run.output, &parse_error, &size);
	RUNNER_CHECK (pkgs == NULL && parse_error != NULL, "a cut dry run parsed");
	g_free (parse_error);
	atropos_run_clear (&run);
	g_string_free (xml, TRUE);

	/* 8 MB without a newline: nothing of it is a whole line. */
	noline = g_string_new (NULL);
	while (noline->len < 8 * 1024 * 1024)
		g_string_append (noline, "0123456789abcdef");
	RUNNER_CHECK (test_write ("/zypper.out", noline->str, 0644), "no file");
	ok = run_command (NULL, plain_argv, &run, 10, NULL);
	want = g_strdup_printf (ATROPOS_CUT_LINE, (guint64) noline->len);
	RUNNER_CHECK (ok && g_strcmp0 (run.output, want) == 0, "8 MB without a newline kept \"%.200s\"", run.output);
	g_free (want);
	atropos_run_clear (&run);
	g_string_free (noline, TRUE);
	return TRUE;
}

/*
 * Resolve's rpm -qa list is read whole. 10,000 installed packages
 * (about 700 KB) are all known, the middle ones too.
 */
static gboolean
runner_rpm_qa_whole (void)
{
	gboolean cancelled = FALSE;
	GHashTable *table;
	gchar *text;
	guint known;
	gboolean middle;

	RUNNER_CHECK (runner_root () &&
		      test_standin ("/usr/bin/rpm",
				    "#!/bin/sh\ni=1\nwhile [ $i -le 10000 ]; do\n"
				    "  printf 'pkg%05d\\t1.0-1\\tx86_64\\tSummary text of installed package number %d\\n' $i $i\n"
				    "  i=$((i+1))\ndone\n"), "no stand-in rpm");
	test_reset ();
	g_clear_pointer (&atropos_rpm_text, g_free);
	text = cached_rpm_qa (NULL, &cancelled);
	RUNNER_CHECK (text != NULL && !cancelled, "rpm -qa did not run");
	table = parse_rpm_qa (text);
	known = g_hash_table_size (table);
	middle = g_hash_table_lookup (table, "pkg05000") != NULL;
	g_hash_table_destroy (table);
	RUNNER_CHECK (known == 10000 && middle, "rpm -qa of 10000 packages: %zu bytes kept, %u known, pkg05000 %s",
		      strlen (text), known, middle ? "known" : "missing");
	g_free (text);
	g_clear_pointer (&atropos_rpm_text, g_free);
	return TRUE;
}

static gboolean
test_runner (void)
{
	gboolean ok;

	atropos_test_wait_divisor = RUNNER_DIVISOR;
	ok = runner_exit_codes () && runner_cancel () && runner_kill_waits () &&
		runner_two_pipes () && runner_progress () && runner_update_thread () &&
		runner_stream_cuts () && runner_line_cap () && runner_cancel_status () &&
		runner_big_output () && runner_rpm_qa_whole ();
	atropos_test_wait_divisor = 1;
	test_root_free ();
	test_reset ();
	return ok;
}









/*
 * Tests for the check, the cache, resolve, the rows and the notification,
 * written the same way.
 *
 * They run the entry points through the seam: stand-in zypper, rpm,
 * transactional-update, runuser and gdbus scripts below the test root
 * record their calls next to themselves ("$0.calls"). The test build's
 * own values: atropos_test_check_secs and atropos_test_second_us (short
 * limits), test_account_uid (an account without the account database),
 * atropos_rpm_text (the rpm -qa cache, cleared between roots).
 */

/* The check's dry run: one package in each section zypper has. */
#define TC_XML \
	"<?xml version='1.0'?>\n" \
	"<stream>\n" \
	"<message type=\"info\">Computing distribution upgrade...</message>\n" \
	"<install-summary download-size=\"18651390\" packages-to-change=\"7\">\n" \
	"<to-upgrade>\n" \
	"<solvable type=\"package\" name=\"bash\" edition=\"5.2-1.1\" arch=\"x86_64\" repository=\"repo-oss\" summary=\"The shell\"/>\n" \
	"<solvable type=\"package\" name=\"glibc\" edition=\"2.44-4.1\" arch=\"x86_64\" repository=\"repo-oss\" summary=\"C library\"/>\n" \
	"</to-upgrade>\n" \
	"<to-install>\n" \
	"<solvable type=\"package\" name=\"newpkg\" edition=\"1-1\" arch=\"noarch\" repository=\"repo-oss\" summary=\"New\"/>\n" \
	"</to-install>\n" \
	"<to-remove>\n" \
	"<solvable type=\"package\" name=\"oldpkg\" edition=\"1-1\" arch=\"noarch\" repository=\"repo-oss\" summary=\"Gone\"/>\n" \
	"</to-remove>\n" \
	"<to-downgrade>\n" \
	"<solvable type=\"package\" name=\"olderpkg\" edition=\"0.9-1\" arch=\"x86_64\" repository=\"repo-oss\" summary=\"Older\"/>\n" \
	"</to-downgrade>\n" \
	"<to-reinstall>\n" \
	"<solvable type=\"package\" name=\"samepkg\" edition=\"2-1\" arch=\"x86_64\" repository=\"repo-oss\" summary=\"Same\"/>\n" \
	"</to-reinstall>\n" \
	"</install-summary>\n" \
	"</stream>\n"
#define TC_ROW_ID ATROPOS_BUNDLE_NAME ";6 packages;noarch;slowroll"
/* T18. GLib puts a no-break space between number and unit in some versions. */
static gchar *
tc_row_summary (void)
{
	gchar *size = g_format_size_full (18651390, G_FORMAT_SIZE_IEC_UNITS);
	gchar *summary = g_strdup_printf ("6 packages, %s to download. They take effect after the next restart.", size);

	g_free (size);
	return summary;
}
#define TC_INTRO "AtropOS installs these updates into a new copy of the system. " \
	"The system you are using now does not change; the updates take effect " \
	"the next time you restart the computer."
#define TC_STOPPED "Stopped before it finished. Nothing was changed."

#define TC_FAIL(...) G_STMT_START { g_printerr ("check: " __VA_ARGS__); g_printerr ("\n"); return FALSE; } G_STMT_END

/* Sets the mtime of a real path below the test root, making a folder if it is missing. */
static gboolean
tc_set_mtime (const gchar *path, gint64 when, gboolean folder)
{
	const gchar *full = atropos_path (path);
	GFile *file;
	gboolean ok;

	if (folder)
		g_mkdir_with_parents (full, 0755);
	else if (!g_file_test (full, G_FILE_TEST_EXISTS) && !test_write (path, "", 0644))
		return FALSE;
	file = g_file_new_for_path (full);
	ok = g_file_set_attribute_uint64 (file, G_FILE_ATTRIBUTE_TIME_MODIFIED, (guint64) when,
					  G_FILE_QUERY_INFO_NONE, NULL, NULL);
	g_object_unref (file);
	return ok;
}

static gint64
tc_mtime (const gchar *path)
{
	GStatBuf st;

	return g_stat (atropos_path (path), &st) == 0 ? (gint64) st.st_mtime : -1;
}

static gint64
tc_now (void)
{
	return g_get_real_time () / G_USEC_PER_SEC;
}

/* The text of a real path below the test root, or "" when it is missing. */
static gchar *
tc_read (const gchar *path)
{
	gchar *text = NULL;

	if (!g_file_get_contents (atropos_path (path), &text, NULL, NULL))
		return g_strdup ("");
	return text;
}

/* How many lines of a file below the test root are exactly LINE. */
static guint
tc_lines (const gchar *path, const gchar *line)
{
	gchar *text = tc_read (path);
	gchar **lines = g_strsplit (text, "\n", -1);
	guint n = 0;

	for (guint i = 0; lines[i] != NULL; i++)
		n += g_strcmp0 (lines[i], line) == 0;
	g_strfreev (lines);
	g_free (text);
	return n;
}

/* Calls a stand-in zypper made: refresh and dup each write one line. */
static guint
tc_zypper_calls (void)
{
	gchar *text = tc_read ("/usr/bin/zypper.calls");
	guint n = 0;

	for (const gchar *p = text; *p != '\0'; p++)
		n += *p == '\n';
	g_free (text);
	return n;
}

/* The markers, older than anything the test writes. */
static const gchar *const tc_folders[] = {
	"/var/cache/zypp/raw", "/etc/zypp/repos.d", "/etc/zypp/services.d", "/var/lib/zypp", NULL,
};
static const gchar *const tc_files[] = {
	"/etc/zypp/repos.d/repo-oss.repo", "/etc/zypp/services.d/openSUSE.service", "/etc/zypp/locks",
	"/var/log/transactional-update.log", "/var/lib/misc/transactional-update.state", NULL,
};

static gboolean
tc_markers_old (void)
{
	gint64 old = tc_now () - 3600;
	gboolean ok = TRUE;

	/* Files first: making a file changes its folder's date. */
	for (guint i = 0; tc_files[i] != NULL; i++)
		ok = ok && tc_set_mtime (tc_files[i], old, FALSE);
	for (guint i = 0; tc_folders[i] != NULL; i++)
		ok = ok && tc_set_mtime (tc_folders[i], old, TRUE);
	return ok;
}

/* GetUpdates as Discover sends it. */
static void
tc_get_updates (void)
{
	test_reset ();
	pk_backend_get_updates (NULL, NULL, 0);
}

static gboolean
tc_standins (void)
{
	return test_standin ("/usr/bin/zypper",
			     "#!/bin/sh\n"
			     "echo \"$*\" >> \"$0.calls\"\n"
			     "case \" $* \" in\n"
			     "*\" refresh \"*) [ -f \"$0.refresh-sleep\" ] && sleep \"$(cat \"$0.refresh-sleep\")\" &&\n"
			     "    : > \"$0.refresh-done\"\n"
			     "    echo 'All repositories have been refreshed.'; exit 0 ;;\n"
			     "esac\n"
			     "[ -f \"$0.sleep\" ] && sleep \"$(cat \"$0.sleep\")\"\n"
			     "cat \"$0.xml\"\n"
			     "[ -f \"$0.stderr\" ] && cat \"$0.stderr\" >&2\n"
			     "exit \"$(cat \"$0.exit\" 2>/dev/null || echo 0)\"\n") &&
		test_write ("/usr/bin/zypper.xml", TC_XML, 0644) &&
		test_standin ("/usr/bin/rpm",
			      "#!/bin/sh\n"
			      "echo call >> \"$0.calls\"\n"
			      "[ -f \"$0.sleep\" ] && sleep \"$(cat \"$0.sleep\")\"\n"
			      "printf 'bash\\t5.1-1.1\\tx86_64\\tThe shell\\n"
			      "oldpkg\\t1-1\\tnoarch\\tGone soon\\n"
			      "samepkg\\t0:2-1\\tx86_64\\tSame\\n'\n") &&
		test_write ("/usr/lib/sysimage/rpm/Packages.db", "db1", 0644) &&
		test_standin ("/usr/sbin/transactional-update",
			      "#!/bin/sh\necho \"$*\" >> \"$0.calls\"\necho 'transactional-update finished'\n") &&
		tc_markers_old ();
}

/* F12: zypper's parse. A whitespace-only error message is no error. */
static gboolean
tc_parse (void)
{
	gchar *error_text = NULL;
	guint64 size = 1;
	GPtrArray *pkgs = parse_zypper_xml ("<?xml version='1.0'?>\n<stream>\n"
					    "<message type=\"error\">\n   \n\t</message>\n</stream>\n",
					    &error_text, &size);

	if (pkgs == NULL || pkgs->len != 0 || error_text != NULL)
		TC_FAIL ("a whitespace-only error message became an error: \"%s\"",
			 error_text != NULL ? error_text : "(none)");
	g_ptr_array_free (pkgs, TRUE);
	pkgs = parse_zypper_xml ("<stream><message type=\"error\"> solver broke \n</message></stream>",
				 &error_text, &size);
	if (pkgs == NULL || g_strcmp0 (error_text, "solver broke") != 0)
		TC_FAIL ("a real error message was lost: \"%s\"", error_text != NULL ? error_text : "(none)");
	g_ptr_array_free (pkgs, TRUE);
	g_free (error_text);
	pkgs = parse_zypper_xml (TC_XML, &error_text, &size);
	if (pkgs == NULL || pkgs->len != 6 || size != 18651390 || error_text != NULL)
		TC_FAIL ("the six-section fixture parsed to %u packages", pkgs != NULL ? pkgs->len : 0);
	g_ptr_array_free (pkgs, TRUE);
	{
		/* U3: a cache line needs all six fields. */
		GPtrArray *cached;

		if (!test_write (ATROPOS_CACHE_FILE,
				 "upgrade\tfoo\t1-1\tx86_64\trepo\n"
				 "upgrade\tbar\t2-1\tx86_64\trepo\tBar\n", 0644))
			TC_FAIL ("could not write the cache");
		cached = read_cache ();
		if (cached == NULL || cached->len != 1 ||
		    g_strcmp0 (((AtroposPkg *) g_ptr_array_index (cached, 0))->name, "bar") != 0)
			TC_FAIL ("read_cache took a five-field line");
		g_ptr_array_free (cached, TRUE);
		g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	}
	{
		/* F14: rpm's "0:" epoch is left out, as in zypper's edition; another epoch stays. */
		GHashTable *table = parse_rpm_qa ("zero\t0:1.0-1\tx86_64\tZ\none\t1:1.0-1\tx86_64\tO\n");
		gboolean ok = installed_has_edition (g_hash_table_lookup (table, "zero"), "1.0-1", "x86_64") &&
			installed_has_edition (g_hash_table_lookup (table, "one"), "1:1.0-1", "x86_64");

		g_hash_table_destroy (table);
		if (!ok)
			TC_FAIL ("rpm's 0: epoch does not match zypper's edition");
	}
	return TRUE;
}

/* F15, F16, F19, F21: GetUpdates, the cache and its markers, RefreshCache. */
static gboolean
tc_check_and_cache (void)
{
	static const struct {
		const gchar *path;
		gboolean folder;
	} markers[] = {
		{ "/var/cache/zypp/raw", TRUE }, { "/etc/zypp/repos.d", TRUE }, { "/var/lib/zypp", TRUE },
		{ "/var/log/transactional-update.log", FALSE },
		/* Also an edited repository or service (the folder keeps its date), a new service, a lock. */
		{ "/etc/zypp/repos.d/repo-oss.repo", FALSE }, { "/etc/zypp/services.d", TRUE },
		{ "/etc/zypp/services.d/openSUSE.service", FALSE }, { "/etc/zypp/locks", FALSE },
	};
	guint calls;
	gchar *id;
	gchar *row_summary = tc_row_summary ();
	gboolean same;

	/* A cold check: refresh and dry run, one row, the cache written. */
	tc_get_updates ();
	calls = tc_zypper_calls ();
	if (test_threads != 1 || test_finished != 1 || test_error_calls != 0 || test_packages != 1 ||
	    calls != 2 || !g_file_test (atropos_path (ATROPOS_CACHE_FILE), G_FILE_TEST_EXISTS))
		TC_FAIL ("cold check: finished %u, errors %u (%s), rows %u, zypper calls %u",
			 test_finished, test_error_calls, test_error_text, test_packages, calls);
	/* F19: T18, a valid id, the same id from the cached list. */
	id = bundle_package_id ();
	same = g_strcmp0 (test_package_summary, row_summary) == 0;
	g_free (row_summary);
	if (g_strcmp0 (test_package_id, TC_ROW_ID) != 0 || !pk_package_id_check (test_package_id) ||
	    g_strcmp0 (id, test_package_id) != 0 || !same)
		TC_FAIL ("row: id \"%s\" (cached list: \"%s\"), summary \"%s\"",
			 test_package_id, id, test_package_summary);
	g_free (id);
	/* F21: the job does not finish in SETUP. */
	if (test_status != PK_STATUS_ENUM_FINISHED)
		TC_FAIL ("cold check finished in status %s", pk_status_enum_to_string (test_status));

	/* A warm check: no zypper, the same row. */
	tc_get_updates ();
	if (tc_zypper_calls () != calls || test_packages != 1 || test_finished != 1 ||
	    g_strcmp0 (test_package_id, TC_ROW_ID) != 0 || test_status != PK_STATUS_ENUM_FINISHED)
		TC_FAIL ("warm check: zypper calls %u (was %u), rows %u, status %s",
			 tc_zypper_calls (), calls, test_packages, pk_status_enum_to_string (test_status));

	/* F15: each marker that is newer than the list makes a new check. */
	for (guint i = 0; i < G_N_ELEMENTS (markers); i++) {
		gint64 cached = tc_mtime (ATROPOS_CACHE_FILE);
		gint64 folder = tc_mtime ("/etc/zypp/repos.d");

		if (!tc_set_mtime (markers[i].path, cached + 1, markers[i].folder) ||
		    tc_mtime ("/etc/zypp/repos.d") != (g_strcmp0 (markers[i].path, "/etc/zypp/repos.d") == 0 ? cached + 1 : folder))
			TC_FAIL ("could not date %s alone", markers[i].path);
		tc_get_updates ();
		if (tc_zypper_calls () != calls + 2 || test_packages != 1)
			TC_FAIL ("newer %s: zypper calls %u, expected %u", markers[i].path, tc_zypper_calls (), calls + 2);
		calls = tc_zypper_calls ();
		if (!tc_markers_old ())
			TC_FAIL ("could not date the markers");
	}
	/* transactional-update 6.2 never writes the old state file: no marker. */
	tc_set_mtime ("/var/lib/misc/transactional-update.state", tc_mtime (ATROPOS_CACHE_FILE) + 1, FALSE);
	tc_get_updates ();
	if (tc_zypper_calls () != calls)
		TC_FAIL ("the old transactional-update.state is still a marker");
	tc_markers_old ();
	/* A list dated in the future, and one older than ten minutes, are stale. */
	tc_set_mtime (ATROPOS_CACHE_FILE, tc_now () + 86400, FALSE);
	tc_get_updates ();
	if (tc_zypper_calls () != calls + 2)
		TC_FAIL ("a cache dated tomorrow was used");
	calls = tc_zypper_calls ();
	tc_set_mtime (ATROPOS_CACHE_FILE, tc_now () - 700, FALSE);
	tc_get_updates ();
	if (tc_zypper_calls () != calls + 2)
		TC_FAIL ("a cache 700 s old was used");
	calls = tc_zypper_calls ();

	/* While a snapshot waits: no row, a restart, no zypper. */
	if (!test_write (ATROPOS_REBOOT_FILE, "", 0644))
		TC_FAIL ("could not write the reboot file");
	tc_get_updates ();
	g_unlink (atropos_path (ATROPOS_REBOOT_FILE));
	if (test_packages != 0 || test_restart != 1 || test_finished != 1 || test_error_calls != 0 ||
	    tc_zypper_calls () != calls || test_status != PK_STATUS_ENUM_FINISHED)
		TC_FAIL ("reboot pending: rows %u, restarts %u, finished %u, zypper calls %u",
			 test_packages, test_restart, test_finished, tc_zypper_calls ());

	/* RefreshCache: only a forced one drops the list and the size. */
	test_reset ();
	pk_backend_refresh_cache (NULL, NULL, FALSE);
	if (test_finished != 1 || !g_file_test (atropos_path (ATROPOS_CACHE_FILE), G_FILE_TEST_EXISTS))
		TC_FAIL ("a plain refresh dropped the list");
	test_reset ();
	pk_backend_refresh_cache (NULL, NULL, TRUE);
	if (test_finished != 1 || g_file_test (atropos_path (ATROPOS_CACHE_FILE), G_FILE_TEST_EXISTS) ||
	    g_file_test (atropos_path (ATROPOS_SIZE_FILE), G_FILE_TEST_EXISTS))
		TC_FAIL ("a forced refresh kept the list or the size");
	tc_get_updates ();
	if (tc_zypper_calls () != calls + 2 || test_packages != 1)
		TC_FAIL ("no check after a forced refresh");
	calls = tc_zypper_calls ();

	/* F12 through the check: a blank error message means no updates. */
	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	test_write ("/usr/bin/zypper.xml", "<?xml version='1.0'?>\n<stream>\n"
		    "<message type=\"error\">\n   \n</message>\n</stream>\n", 0644);
	tc_get_updates ();
	test_write ("/usr/bin/zypper.xml", TC_XML, 0644);
	if (test_error_calls != 0 || test_packages != 0 || test_finished != 1)
		TC_FAIL ("blank error message: errors %u (%s), rows %u",
			 test_error_calls, test_error_text, test_packages);
	calls = tc_zypper_calls ();

	/* A failed dry run: one error, finished once, no row. */
	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	test_write ("/usr/bin/zypper.exit", "4\n", 0644);
	test_write ("/usr/bin/zypper.stderr", "Problem retrieving the repository index file.\n", 0644);
	tc_get_updates ();
	g_unlink (atropos_path ("/usr/bin/zypper.exit"));
	g_unlink (atropos_path ("/usr/bin/zypper.stderr"));
	if (test_error_calls != 1 || test_finished != 1 || test_packages != 0)
		TC_FAIL ("failed dry run: errors %u, finished %u, rows %u",
			 test_error_calls, test_finished, test_packages);
	calls = tc_zypper_calls ();

	/* U6: a dry run that stalls stops at the limit and says the servers did not answer. */
	{
		gint64 started = g_get_monotonic_time ();
		guint check_secs = atropos_test_check_secs;

		/* One limit for the check: the refresh runs, the dry run gets the 2 s left. */
		atropos_test_check_secs = 3;
		test_write ("/usr/bin/zypper.sleep", "30\n", 0644);
		tc_get_updates ();
		g_unlink (atropos_path ("/usr/bin/zypper.sleep"));
		atropos_test_check_secs = check_secs;
		if (test_error_code != PK_ERROR_ENUM_REPO_NOT_AVAILABLE || test_finished != 1 ||
		    tc_zypper_calls () != calls + 2 || g_get_monotonic_time () - started > 15 * G_USEC_PER_SEC)
			TC_FAIL ("stalled dry run: %s: %s", pk_error_enum_to_string (test_error_code),
				 test_error_text);
		calls = tc_zypper_calls ();
	}

	/* T13: Cancel during the network wait. */
	test_reset ();
	test_cancelled = TRUE;
	pk_backend_get_updates (NULL, NULL, 0);
	if (test_error_code != PK_ERROR_ENUM_TRANSACTION_CANCELLED ||
	    g_strcmp0 (test_error_text, TC_STOPPED) != 0 || test_finished != 1 ||
	    tc_zypper_calls () != calls)
		TC_FAIL ("cancel before the check: %s: \"%s\", zypper calls %u",
			 pk_error_enum_to_string (test_error_code), test_error_text, tc_zypper_calls ());

	/* U7: offline, the check waits 45 seconds for the network, then tries anyway. */
	{
		gint64 started;
		gint64 took;

		atropos_test_second_us = 10000;		/* 45 "seconds" are 450 ms */
		test_reset ();
		test_online = FALSE;
		started = g_get_monotonic_time ();
		wait_for_network (NULL, NULL, G_MAXINT64);
		took = g_get_monotonic_time () - started;
		if (took < 400000 || took > 2500000)
			TC_FAIL ("network wait took %lld ms, expected 450", (long long) (took / 1000));
		test_cancelled = TRUE;
		started = g_get_monotonic_time ();
		wait_for_network (NULL, NULL, G_MAXINT64);
		if (g_get_monotonic_time () - started > 100000)
			TC_FAIL ("Cancel did not end the network wait");
		test_reset ();
		test_online = FALSE;
		pk_backend_get_updates (NULL, NULL, 0);
		atropos_test_second_us = G_USEC_PER_SEC;
		if (tc_zypper_calls () != calls + 2 || test_packages != 1 || test_error_calls != 0)
			TC_FAIL ("offline check did not try zypper after the wait: calls %u, rows %u",
				 tc_zypper_calls (), test_packages);
		calls = tc_zypper_calls ();
	}
	return TRUE;
}

/*
 * F17: the check's two zypper calls, word for word, with no
 * --gpg-auto-import-keys. A check never trusts a new key on its own.
 */
static gboolean
tc_check_argv (void)
{
	if (tc_lines ("/usr/bin/zypper.calls", "--non-interactive refresh") == 0 ||
	    tc_lines ("/usr/bin/zypper.calls",
		      "--xmlout --non-interactive --no-cd dup --dry-run -y --auto-agree-with-product-licenses") == 0 ||
	    tc_lines ("/usr/bin/zypper.calls", "--non-interactive refresh") +
	    tc_lines ("/usr/bin/zypper.calls",
		      "--xmlout --non-interactive --no-cd dup --dry-run -y --auto-agree-with-product-licenses") !=
	    tc_zypper_calls ()) {
		gchar *calls = tc_read ("/usr/bin/zypper.calls");

		g_printerr ("check: zypper was called with other options:\n%s", calls);
		g_free (calls);
		return FALSE;
	}
	return TRUE;
}

/* F13, F14, the rpm -qa cache (U8) and Cancel (T13) in Resolve. */
static gboolean
tc_resolve (void)
{
	gchar *bash[] = { "bash", NULL };
	gchar *oldpkg[] = { "oldpkg", NULL };
	gchar *samepkg[] = { "samepkg", NULL };
	gchar *row[] = { (gchar *) TC_ROW_ID, NULL };
	gint64 db_time;

	/* The list of the last check (6 packages). */
	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	tc_get_updates ();
	g_clear_pointer (&atropos_rpm_text, g_free);

	/* Installed from rpm -qa, available from the list. */
	test_reset ();
	pk_backend_resolve (NULL, NULL, 0, bash);
	if (test_packages != 2 || test_finished != 1 || tc_lines ("/usr/bin/rpm.calls", "call") != 1 ||
	    g_strcmp0 (test_package_id, "bash;5.2-1.1;x86_64;repo-oss") != 0)
		TC_FAIL ("resolve bash: %u packages, last \"%s\", rpm calls %u", test_packages,
			 test_package_id, tc_lines ("/usr/bin/rpm.calls", "call"));
	/* F13: a package the dup removes is not available. */
	test_reset ();
	pk_backend_resolve (NULL, NULL, pk_bitfield_value (PK_FILTER_ENUM_NOT_INSTALLED), oldpkg);
	if (test_packages != 0 || test_finished != 1)
		TC_FAIL ("resolve ~installed oldpkg (to be removed): %u packages, last \"%s\"",
			 test_packages, test_package_id);
	/* F14: installed samepkg 0:2-1 is the list's samepkg 2-1, so it is not offered again. */
	test_reset ();
	pk_backend_resolve (NULL, NULL, 0, samepkg);
	if (test_packages != 1 || g_strcmp0 (test_package_id, "samepkg;2-1;x86_64;installed") != 0)
		TC_FAIL ("resolve samepkg (epoch 0): %u packages, last \"%s\"", test_packages, test_package_id);
	/* The row's id matches by name: nothing in rpm or the list is called that. */
	test_reset ();
	pk_backend_resolve (NULL, NULL, 0, row);
	if (test_packages != 0 || test_finished != 1 || test_error_calls != 0)
		TC_FAIL ("resolve of the row: %u packages", test_packages);

	/* The rpm -qa answer is kept until the database file changes, by date or by size (U8). */
	if (tc_lines ("/usr/bin/rpm.calls", "call") != 1)
		TC_FAIL ("rpm -qa ran again with the same database: %u", tc_lines ("/usr/bin/rpm.calls", "call"));
	db_time = tc_mtime ("/usr/lib/sysimage/rpm/Packages.db");
	test_write ("/usr/lib/sysimage/rpm/Packages.db", "db22", 0644);
	tc_set_mtime ("/usr/lib/sysimage/rpm/Packages.db", db_time, FALSE);
	test_reset ();
	pk_backend_resolve (NULL, NULL, 0, bash);
	if (tc_lines ("/usr/bin/rpm.calls", "call") != 2)
		TC_FAIL ("a database of another size kept the old rpm -qa");
	tc_set_mtime ("/usr/lib/sysimage/rpm/Packages.db", db_time - 60, FALSE);
	test_reset ();
	pk_backend_resolve (NULL, NULL, 0, bash);
	if (tc_lines ("/usr/bin/rpm.calls", "call") != 3)
		TC_FAIL ("a database of another date kept the old rpm -qa");

	/* T13: Cancel while rpm -qa runs. */
	g_clear_pointer (&atropos_rpm_text, g_free);
	test_write ("/usr/bin/rpm.sleep", "30\n", 0644);
	test_reset ();
	test_cancelled = TRUE;
	pk_backend_resolve (NULL, NULL, 0, bash);
	g_unlink (atropos_path ("/usr/bin/rpm.sleep"));
	if (test_error_code != PK_ERROR_ENUM_TRANSACTION_CANCELLED ||
	    g_strcmp0 (test_error_text, TC_STOPPED) != 0 || test_finished != 1 || test_packages != 0)
		TC_FAIL ("cancelled resolve: %s: \"%s\", finished %u",
			 pk_error_enum_to_string (test_error_code), test_error_text, test_finished);
	g_clear_pointer (&atropos_rpm_text, g_free);
	return TRUE;
}

/* F19, F21, T16, T17, T19, T20: details, update detail, refusals, the update's own id. */
static gboolean
tc_rows (void)
{
	gchar *row[] = { (gchar *) TC_ROW_ID, NULL };
	gchar *bash[] = { "bash;5.2-1.1;x86_64;repo-oss", NULL };
	gchar *row_summary = tc_row_summary ();
	gboolean same;

	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	tc_get_updates ();
	test_reset ();
	pk_backend_get_details (NULL, NULL, row);
	same = g_strcmp0 (test_details_summary, row_summary) == 0;
	g_free (row_summary);
	if (g_strcmp0 (test_details_id, TC_ROW_ID) != 0 || !same ||
	    g_strcmp0 (test_details_text, TC_INTRO " Updated: bash 5.2-1.1, glibc 2.44-4.1. New: newpkg 1-1. "
		       "Removed: oldpkg 1-1. Older version: olderpkg 0.9-1. Reinstalled: samepkg 2-1.") != 0 ||
	    test_details_size != 18651390 || test_finished != 1 || test_status != PK_STATUS_ENUM_FINISHED)
		TC_FAIL ("row details: \"%s\" / \"%s\" / %lu, status %s", test_details_summary,
			 test_details_text, test_details_size, pk_status_enum_to_string (test_status));
	test_reset ();
	pk_backend_get_details (NULL, NULL, bash);
	if (g_strcmp0 (test_details_summary, "The shell") != 0 ||
	    g_strcmp0 (test_details_text, "Part of the system updates. Takes effect after the next restart.") != 0 ||
	    test_finished != 1 || test_status != PK_STATUS_ENUM_FINISHED)
		TC_FAIL ("package details: \"%s\" / \"%s\"", test_details_summary, test_details_text);
	test_reset ();
	pk_backend_get_update_detail (NULL, NULL, row);
	if (g_strcmp0 (test_update_text, "Installs all system updates in the background while you keep "
		       "working. They take effect the next time you restart the computer.") != 0 ||
	    g_strcmp0 (test_update_changelog, "Restart the computer when you are ready.") != 0 ||
	    test_finished != 1 || test_status != PK_STATUS_ENUM_FINISHED)
		TC_FAIL ("update detail: \"%s\" / \"%s\"", test_update_text, test_update_changelog);

	/* Update All without ids: the fallback id is the row's id from the same list. */
	test_reset ();
	pk_backend_update_packages (NULL, NULL, 0, NULL);
	if (g_strcmp0 (test_package_id, TC_ROW_ID) != 0)
		TC_FAIL ("the update's own id \"%s\" is not the row's", test_package_id);

	/* Without a list: no count in the id, the details say only what happens. */
	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	test_reset ();
	pk_backend_get_details (NULL, NULL, row);
	if (g_strcmp0 (test_details_summary, "System updates") != 0 ||
	    g_strcmp0 (test_details_text, TC_INTRO) != 0)
		TC_FAIL ("details without a list: \"%s\" / \"%s\"", test_details_summary, test_details_text);
	{
		gchar *id = bundle_package_id ();
		gboolean ok = g_strcmp0 (id, ATROPOS_BUNDLE_NAME ";pending;noarch;slowroll") == 0;

		g_free (id);
		if (!ok)
			TC_FAIL ("the id without a list is not \"pending\"");
	}
	{
		/* One package reads "1 package". */
		gchar *one = bundle_summary (1, 0);
		gchar *id = bundle_package_id_for (1);
		gboolean ok = g_strcmp0 (one, "1 package. They take effect after the next restart.") == 0 &&
			g_strcmp0 (id, ATROPOS_BUNDLE_NAME ";1 package;noarch;slowroll") == 0;

		g_free (one);
		g_free (id);
		if (!ok)
			TC_FAIL ("one package was not \"1 package\"");
	}

	/* T16, T17. */
	test_reset ();
	pk_backend_install_packages (NULL, NULL, 0, bash);
	if (test_error_code != PK_ERROR_ENUM_NOT_SUPPORTED || test_finished != 1 ||
	    g_strcmp0 (test_error_text, "AtropOS installs apps from Flathub: find the app in Discover. "
		       "System packages are not installed one by one.") != 0)
		TC_FAIL ("install refusal: \"%s\"", test_error_text);
	test_reset ();
	pk_backend_remove_packages (NULL, NULL, 0, bash, FALSE, FALSE);
	if (test_error_code != PK_ERROR_ENUM_NOT_SUPPORTED || test_finished != 1 ||
	    g_strcmp0 (test_error_text, "This is part of the AtropOS system and cannot be removed.") != 0)
		TC_FAIL ("remove refusal: \"%s\"", test_error_text);
	return TRUE;
}

/* Runs the main context until no notification is in flight, at most 10 s. */
static void
tc_reap_notify (void)
{
	gint64 until = g_get_monotonic_time () + 10 * G_USEC_PER_SEC;
	gboolean inflight = TRUE;

	while (inflight && g_get_monotonic_time () < until) {
		while (g_main_context_iteration (NULL, FALSE))
			;
		g_mutex_lock (&atropos_notify_lock);
		inflight = atropos_notify_inflight;
		g_mutex_unlock (&atropos_notify_lock);
		if (inflight)
			g_usleep (20000);
	}
}

/* F20, T21: the notification's command, its environment and its once-only stamp. */
static gboolean
tc_notify (void)
{
	const gchar *gdbus = atropos_path ("/usr/bin/gdbus");
	gchar *expected;
	gchar *args;
	gchar *env;
	gchar *stamp;
	gchar **lines;
	guint others = 0;

	if (!test_standin ("/usr/sbin/runuser",
			   "#!/bin/sh\n"
			   "printf '%s\\n' \"$@\" > \"$0.args\"\n"
			   "env > \"$0.env\"\n"
			   "while [ \"$#\" -gt 0 ] && [ \"$1\" != -- ]; do shift; done\n"
			   "shift\n"
			   "exec \"$@\"\n") ||
	    !test_standin ("/usr/bin/gdbus",
			   "#!/bin/sh\n"
			   "printf '%s\\n' \"$@\" >> \"$0.calls\"\n"
			   "echo '(uint32 7,)'\n"
			   "exit \"$(cat \"$0.exit\" 2>/dev/null || echo 0)\"\n") ||
	    !test_write ("/run/user/1000/bus", "", 0644) ||
	    !test_write (ATROPOS_REBOOT_FILE, "", 0644) ||
	    !tc_set_mtime (ATROPOS_REBOOT_FILE, 1798000000, FALSE))
		TC_FAIL ("could not write the notification stand-ins");
	g_unlink (atropos_path (ATROPOS_NOTIFIED_FILE));
	test_account_uid = 1000;
	/* Nothing of the daemon's own environment reaches the user's session. */
	g_setenv ("ATROPOS_TEST_LEAK", "1", TRUE);

	test_reset ();
	test_uid = 1000;
	notify_update_installed (NULL);
	tc_reap_notify ();
	args = tc_read ("/usr/sbin/runuser.args");
	expected = g_strdup_printf ("-u\natropos-tester\n-m\n--\n%s\ncall\n--session\n"
				    "--dest\norg.freedesktop.Notifications\n"
				    "--object-path\n/org/freedesktop/Notifications\n"
				    "--method\norg.freedesktop.Notifications.Notify\n"
				    "AtropOS\n@u 0\nsystem-software-update\n"
				    "System updates ready\n"
				    "The updates take effect when you restart the computer. "
				    "You can keep working until then.\n"
				    "@as []\n@a{sv} {}\n@i -1\n", gdbus);
	if (g_strcmp0 (args, expected) != 0) {
		g_printerr ("check: notification command:\n%s\nexpected:\n%s\n", args, expected);
		return FALSE;
	}
	g_free (args);
	g_free (expected);
	env = tc_read ("/usr/sbin/runuser.env");
	lines = g_strsplit (env, "\n", -1);
	for (guint i = 0; lines[i] != NULL; i++) {
		/* The shell adds PWD, SHLVL and _. */
		if (lines[i][0] != '\0' && !g_str_has_prefix (lines[i], "PWD=") &&
		    !g_str_has_prefix (lines[i], "OLDPWD=") &&
		    !g_str_has_prefix (lines[i], "SHLVL=") && !g_str_has_prefix (lines[i], "_="))
			others++;
	}
	g_strfreev (lines);
	if (others != 4 || strstr (env, "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus\n") == NULL ||
	    strstr (env, "XDG_RUNTIME_DIR=/run/user/1000\n") == NULL ||
	    strstr (env, "HOME=/home/atropos-tester\n") == NULL ||
	    strstr (env, "PATH=/usr/bin:/usr/sbin:/bin\n") == NULL || strstr (env, "ATROPOS_TEST_LEAK") != NULL) {
		g_printerr ("check: notification environment:\n%s", env);
		return FALSE;
	}
	g_free (env);
	g_unsetenv ("ATROPOS_TEST_LEAK");
	stamp = tc_read (ATROPOS_NOTIFIED_FILE);
	if (tc_lines ("/usr/bin/gdbus.calls", "call") != 1 || g_strcmp0 (stamp, "1798000000\n") != 0)
		TC_FAIL ("notification: gdbus calls %u, stamp \"%s\"", tc_lines ("/usr/bin/gdbus.calls", "call"), stamp);
	g_free (stamp);

	/* The same staged update again (Update All twice): nothing. */
	test_reset ();
	test_uid = 1000;
	notify_update_installed (NULL);
	tc_reap_notify ();
	if (tc_lines ("/usr/bin/gdbus.calls", "call") != 1)
		TC_FAIL ("the same staged update was announced twice");
	/* Root, system accounts and a user without a session bus get none. */
	tc_set_mtime (ATROPOS_REBOOT_FILE, 1798000100, FALSE);
	test_uid = 999;
	notify_update_installed (NULL);
	test_uid = 1001;
	notify_update_installed (NULL);
	tc_reap_notify ();
	if (tc_lines ("/usr/bin/gdbus.calls", "call") != 1)
		TC_FAIL ("a notification went to uid 999 or to a user without a bus");
	/* A failed gdbus leaves the stamp, so the next staging tries again. */
	test_write ("/usr/bin/gdbus.exit", "1\n", 0644);
	test_uid = 1000;
	notify_update_installed (NULL);
	tc_reap_notify ();
	g_unlink (atropos_path ("/usr/bin/gdbus.exit"));
	stamp = tc_read (ATROPOS_NOTIFIED_FILE);
	if (tc_lines ("/usr/bin/gdbus.calls", "call") != 2 || g_strcmp0 (stamp, "1798000000\n") != 0)
		TC_FAIL ("failed gdbus: calls %u, stamp \"%s\"", tc_lines ("/usr/bin/gdbus.calls", "call"), stamp);
	g_free (stamp);
	notify_update_installed (NULL);
	tc_reap_notify ();
	stamp = tc_read (ATROPOS_NOTIFIED_FILE);
	if (tc_lines ("/usr/bin/gdbus.calls", "call") != 3 || g_strcmp0 (stamp, "1798000100\n") != 0)
		TC_FAIL ("a new staged update: calls %u, stamp \"%s\"", tc_lines ("/usr/bin/gdbus.calls", "call"), stamp);
	g_free (stamp);
	g_unlink (atropos_path (ATROPOS_REBOOT_FILE));
	test_account_uid = 0;
	return TRUE;
}

/*
 * Recorded runs (zypper 1.14.103's dry run against local test repositories
 * with throwaway keys), compared whole. A vendor change (TQ_S_VENDOR_V2):
 * alpha, beta, gamma A -> B, delta A -> A, epsilon a downgrade to B. A EULA
 * (TQ_S_EULA): exit 4 after a complete summary. Sizes (TQ_S_SIZE_S1): alpha
 * grows from 1 MiB to 3 MiB.
 */
#define TQ_S_VENDOR_V2 \
	"<?xml version='1.0'?>\n" \
	"<stream>\n" \
	"<message type=\"info\">Loading repository data...</message>\n" \
	"<message type=\"info\">Reading installed packages...</message>\n" \
	"<message type=\"warning\">You are about to do a distribution upgrade with all enabled repositories. Make sure these repositories are compatible before you continue. See &apos;man zypper&apos; for more information about this command.</message>\n" \
	"<message type=\"info\">Computing distribution upgrade...</message>\n" \
	"<install-summary download-size=\"53769\" space-usage-diff=\"0\" space-usage-installed=\"20480\" space-usage-removed=\"20480\" packages-to-change=\"5\" need-restart=\"0\" need-reboot=\"0\">\n" \
	"<to-upgrade>\n" \
	"<solvable type=\"package\" name=\"alpha\" edition=\"1.1-1\" arch=\"noarch\" repository=\"repo-b\" edition-old=\"1.0-1\" arch-old=\"noarch\" summary=\"S test package alpha\">\n" \
	"<description>S test package alpha 1.1</description></solvable>\n" \
	"<solvable type=\"package\" name=\"beta\" edition=\"1.1-1\" arch=\"noarch\" repository=\"repo-b\" edition-old=\"1.0-1\" arch-old=\"noarch\" summary=\"S test package beta\">\n" \
	"<description>S test package beta 1.1</description></solvable>\n" \
	"<solvable type=\"package\" name=\"delta\" edition=\"1.1-1\" arch=\"noarch\" repository=\"repo-a\" edition-old=\"1.0-1\" arch-old=\"noarch\" summary=\"S test package delta\">\n" \
	"<description>S test package delta 1.1</description></solvable>\n" \
	"<solvable type=\"package\" name=\"gamma\" edition=\"1.1-1\" arch=\"noarch\" repository=\"repo-b\" edition-old=\"1.0-1\" arch-old=\"noarch\" summary=\"S test package gamma\">\n" \
	"<description>S test package gamma 1.1</description></solvable>\n" \
	"</to-upgrade>\n" \
	"<to-downgrade>\n" \
	"<solvable type=\"package\" name=\"epsilon\" edition=\"1.0-1\" arch=\"noarch\" repository=\"repo-b\" edition-old=\"2.0-1\" arch-old=\"noarch\" summary=\"S test package epsilon\">\n" \
	"<description>S test package epsilon 1.0</description></solvable>\n" \
	"</to-downgrade>\n" \
	"<to-change-vendor>\n" \
	"<solvable type=\"package\" name=\"alpha\" edition=\"1.1-1\" arch=\"noarch\" repository=\"repo-b\" edition-old=\"1.0-1\" arch-old=\"noarch\" summary=\"S test package alpha\">\n" \
	"<description>S test package alpha 1.1</description></solvable>\n" \
	"<solvable type=\"package\" name=\"beta\" edition=\"1.1-1\" arch=\"noarch\" repository=\"repo-b\" edition-old=\"1.0-1\" arch-old=\"noarch\" summary=\"S test package beta\">\n" \
	"<description>S test package beta 1.1</description></solvable>\n" \
	"<solvable type=\"package\" name=\"epsilon\" edition=\"1.0-1\" arch=\"noarch\" repository=\"repo-b\" edition-old=\"2.0-1\" arch-old=\"noarch\" summary=\"S test package epsilon\">\n" \
	"<description>S test package epsilon 1.0</description></solvable>\n" \
	"<solvable type=\"package\" name=\"gamma\" edition=\"1.1-1\" arch=\"noarch\" repository=\"repo-b\" edition-old=\"1.0-1\" arch-old=\"noarch\" summary=\"S test package gamma\">\n" \
	"<description>S test package gamma 1.1</description></solvable>\n" \
	"</to-change-vendor>\n" \
	"</install-summary>\n" \
	"<prompt id=\"0\">\n" \
	"<text>Backend:  single_rpmtrans --dry-run\n" \
	"Continue?</text>\n" \
	"<option default=\"1\" value=\"y\" desc=\"Yes, accept the summary and proceed with installation/removal of packages.\"/>\n" \
	"<option value=\"n\" desc=\"No, cancel the operation.\"/>\n" \
	"<option value=\"v\" desc=\"Toggle display of package versions.\"/>\n" \
	"<option value=\"a\" desc=\"Toggle display of package architectures.\"/>\n" \
	"<option value=\"r\" desc=\"Toggle display of repositories from which the packages will be installed.\"/>\n" \
	"<option value=\"m\" desc=\"Toggle display of package vendor names.\"/>\n" \
	"<option value=\"d\" desc=\"Toggle between showing all details and as few details as possible.\"/>\n" \
	"<option value=\"g\" desc=\"View the summary in pager.\"/>\n" \
	"</prompt>\n" \
	"<progress id=\"fileconflict-check\" name=\"Checking for file conflicts:\"/>\n" \
	"<progress id=\"fileconflict-check\" name=\"Checking for file conflicts:\" value=\"0\"/>\n" \
	"<progress id=\"fileconflict-check\" name=\"Checking for file conflicts: (1 skipped)\" value=\"0\"/>\n" \
	"<progress id=\"fileconflict-check\" name=\"Checking for file conflicts: (1 skipped)\" done=\"1\"/>\n" \
	"<fileconflict-summary><message type=\"warning\">5 packages had to be excluded from file conflicts check because they are not yet downloaded.</message>\n" \
	"<message type=\"info\">    Note: Checking for file conflicts requires not installed packages to be downloaded in advance in\n" \
	"    order to access their file lists. See option &apos;--download-in-advance / --dry-run --download-only&apos;\n" \
	"    in the zypper manual page for details.</message>\n" \
	"</fileconflict-summary></stream>\n"
#define TQ_S_EULA \
	"<?xml version='1.0'?>\n" \
	"<stream>\n" \
	"<message type=\"info\">Loading repository data...</message>\n" \
	"<message type=\"info\">Reading installed packages...</message>\n" \
	"<message type=\"info\">Computing distribution upgrade...</message>\n" \
	"<install-summary download-size=\"21514\" space-usage-diff=\"0\" space-usage-installed=\"8192\" space-usage-removed=\"8192\" packages-to-change=\"2\" need-restart=\"0\" need-reboot=\"0\">\n" \
	"<to-upgrade>\n" \
	"<solvable type=\"package\" name=\"alpha\" edition=\"1.1-1\" arch=\"noarch\" repository=\"eula\" edition-old=\"1.0-1\" arch-old=\"noarch\" summary=\"S test package alpha\">\n" \
	"<description>S test package alpha 1.1</description></solvable>\n" \
	"<solvable type=\"package\" name=\"eulapkg\" edition=\"1.1-1\" arch=\"noarch\" repository=\"eula\" edition-old=\"1.0-1\" arch-old=\"noarch\" summary=\"S test package eulapkg\">\n" \
	"<description>S test package eulapkg 1.1</description></solvable>\n" \
	"</to-upgrade>\n" \
	"</install-summary>\n" \
	"<prompt id=\"0\">\n" \
	"<text>Backend:  single_rpmtrans --dry-run\n" \
	"Continue?</text>\n" \
	"<option default=\"1\" value=\"y\" desc=\"Yes, accept the summary and proceed with installation/removal of packages.\"/>\n" \
	"<option value=\"n\" desc=\"No, cancel the operation.\"/>\n" \
	"<option value=\"v\" desc=\"Toggle display of package versions.\"/>\n" \
	"<option value=\"a\" desc=\"Toggle display of package architectures.\"/>\n" \
	"<option value=\"r\" desc=\"Toggle display of repositories from which the packages will be installed.\"/>\n" \
	"<option value=\"m\" desc=\"Toggle display of package vendor names.\"/>\n" \
	"<option value=\"d\" desc=\"Toggle between showing all details and as few details as possible.\"/>\n" \
	"<option value=\"g\" desc=\"View the summary in pager.\"/>\n" \
	"</prompt>\n" \
	"<message type=\"info\">In order to install &apos;eulapkg&apos;, you must agree to terms of the following license agreement:\n" \
	"\n" \
	"S TEST LICENCE AGREEMENT. This is a throwaway test licence. Do you accept it?\n" \
	"</message>\n" \
	"<prompt id=\"10\">\n" \
	"<text>Do you agree with the terms of the license?</text>\n" \
	"<option value=\"yes\" desc=\"\"/>\n" \
	"<option default=\"1\" value=\"no\" desc=\"\"/>\n" \
	"</prompt>\n" \
	"<message type=\"info\">Aborting installation due to the need for license confirmation.</message>\n" \
	"<message type=\"info\">Please restart the operation in interactive mode and confirm your agreement with required licenses, or use the --auto-agree-with-licenses option.</message>\n" \
	"</stream>\n"
#define TQ_S_SIZE_S1 \
	"<?xml version='1.0'?>\n" \
	"<stream>\n" \
	"<message type=\"info\">Loading repository data...</message>\n" \
	"<message type=\"info\">Reading installed packages...</message>\n" \
	"<message type=\"info\">Computing distribution upgrade...</message>\n" \
	"<install-summary download-size=\"3152385\" space-usage-diff=\"2097152\" space-usage-installed=\"3145728\" space-usage-removed=\"1048576\" packages-to-change=\"1\" need-restart=\"0\" need-reboot=\"0\">\n" \
	"<to-upgrade>\n" \
	"<solvable type=\"package\" name=\"alpha\" edition=\"1.1-1\" arch=\"noarch\" repository=\"repo-a\" edition-old=\"1.0-1\" arch-old=\"noarch\" summary=\"S test package alpha\">\n" \
	"<description>S test package alpha 1.1</description></solvable>\n" \
	"</to-upgrade>\n" \
	"</install-summary>\n" \
	"<prompt id=\"0\">\n" \
	"<text>Backend:  single_rpmtrans --dry-run\n" \
	"Continue?</text>\n" \
	"<option default=\"1\" value=\"y\" desc=\"Yes, accept the summary and proceed with installation/removal of packages.\"/>\n" \
	"<option value=\"n\" desc=\"No, cancel the operation.\"/>\n" \
	"<option value=\"v\" desc=\"Toggle display of package versions.\"/>\n" \
	"<option value=\"a\" desc=\"Toggle display of package architectures.\"/>\n" \
	"<option value=\"r\" desc=\"Toggle display of repositories from which the packages will be installed.\"/>\n" \
	"<option value=\"m\" desc=\"Toggle display of package vendor names.\"/>\n" \
	"<option value=\"d\" desc=\"Toggle between showing all details and as few details as possible.\"/>\n" \
	"<option value=\"g\" desc=\"View the summary in pager.\"/>\n" \
	"</prompt>\n" \
	"<progress id=\"fileconflict-check\" name=\"Checking for file conflicts:\"/>\n" \
	"<progress id=\"fileconflict-check\" name=\"Checking for file conflicts:\" value=\"0\"/>\n" \
	"<progress id=\"fileconflict-check\" name=\"Checking for file conflicts: (1 skipped)\" value=\"0\"/>\n" \
	"<progress id=\"fileconflict-check\" name=\"Checking for file conflicts: (1 skipped)\" done=\"1\"/>\n" \
	"<fileconflict-summary><message type=\"warning\">1 package had to be excluded from file conflicts check because it is not yet download.</message>\n" \
	"<message type=\"info\">    Note: Checking for file conflicts requires not installed packages to be downloaded in advance in\n" \
	"    order to access their file lists. See option &apos;--download-in-advance / --dry-run --download-only&apos;\n" \
	"    in the zypper manual page for details.</message>\n" \
	"</fileconflict-summary></stream>\n"

/*
 * Tests of the check, the row, the details and the free space. Expected
 * texts are the agreed texts, compared whole. GLib puts its own separator
 * between number and unit (a no-break space in 2.90), so tq_sizes () writes
 * the literals' sizes that way.
 */
static gchar *
tq_sizes (const gchar *text)
{
	static const gchar *const units[] = { " KiB", " MiB", " GiB", " TiB" };
	gchar *kib = g_format_size_full (1024, G_FORMAT_SIZE_IEC_UNITS);
	gchar *sep = g_strndup (kib + 3, strlen (kib) - 3 - 3);	/* between "1.0" and "KiB" */
	gchar *out = g_strdup (text);

	for (guint i = 0; i < G_N_ELEMENTS (units); i++) {
		gchar *to = g_strconcat (sep, units[i] + 1, NULL);
		gchar *next = replace_all (out, units[i], to);

		g_free (to);
		g_free (out);
		out = next;
	}
	g_free (kib);
	g_free (sep);
	return out;
}

/* TRUE when the sent error is CODE with TEXT (the agreed words, sizes as GLib writes them). */
static gboolean
tq_error_is (PkErrorEnum code, const gchar *text)
{
	gchar *expected = tq_sizes (text);
	gboolean ok = test_error_calls == 1 && test_finished == 1 && test_error_code == code &&
		g_strcmp0 (test_error_text, expected) == 0;

	if (!ok)
		g_printerr ("check: sent %s (%u errors, %u finished)\n  sent: %s\n  want: %s\n",
			    pk_error_enum_to_string (test_error_code), test_error_calls, test_finished,
			    test_error_text != NULL ? test_error_text : "(none)", expected);
	g_free (expected);
	return ok;
}

#define TQ_T12_OFFLINE "Could not check for updates because this computer is not connected to " \
	"the internet. Connect to a network and check again."
#define TQ_T12_TIMEOUT "Could not check for updates because the update servers did not answer " \
	"in time. The connection may be slow or unstable. Try again later."

/*
 * Case 2's bound. Measured in a Slowroll container (ATROPOS_PK_TEST_TIMES):
 * the check ends at 4.0-4.2 s (the dry run gets the whole seconds left
 * before the 5 s limit); with the deadline restarted after the network wait
 * it ends at 6.0-6.2 s. The bound sits between them, 0.9 s from each.
 */
#define ATROPOS_TEST_CASE2_MAX_US ((gint64) 5100000)

/*
 * One limit for the network wait, the refresh and the dry run. Each stand-in
 * uses most of a short test limit; the check ends within the limit +
 * ATROPOS_CHECK_KILL_SECS (here / 20) + 1 s.
 */
static gboolean
tc_deadline (void)
{
	guint check_secs = atropos_test_check_secs;
	gint64 started;
	gint64 took;
	guint calls;
	gboolean ok = TRUE;

	atropos_test_wait_divisor = 20;
	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	calls = tc_zypper_calls ();

	/* Offline: the wait (45 wait-seconds, 2.25 s here) ends at the limit (1 s), and no command starts. */
	atropos_test_second_us = G_USEC_PER_SEC / 20;
	atropos_test_check_secs = 20;
	test_reset ();
	test_online = FALSE;
	started = g_get_monotonic_time ();
	pk_backend_get_updates (NULL, NULL, 0);
	took = g_get_monotonic_time () - started;
	if (!tq_error_is (PK_ERROR_ENUM_NO_NETWORK, TQ_T12_OFFLINE) || tc_zypper_calls () != calls ||
	    took < 800000 || took > 1500000) {
		g_printerr ("check: deadline in the wait: %lld ms, zypper calls %u (was %u)\n",
			    (long long) (took / 1000), tc_zypper_calls (), calls);
		ok = FALSE;
	}

	/*
	 * Offline, all three: the wait 1.8 s (45 wait-seconds of 40 ms), the
	 * refresh 1 s, the dry run 4 s: 6.8 s together, the limit 5 s. The dry
	 * run gets the whole seconds that are left and is stopped.
	 */
	atropos_test_second_us = 40000;
	atropos_test_check_secs = 125;
	test_write ("/usr/bin/zypper.refresh-sleep", "1\n", 0644);
	test_write ("/usr/bin/zypper.sleep", "8\n", 0644);
	test_reset ();
	test_online = FALSE;
	started = g_get_monotonic_time ();
	pk_backend_get_updates (NULL, NULL, 0);
	took = g_get_monotonic_time () - started;
	if (ok && (!tq_error_is (PK_ERROR_ENUM_NO_NETWORK, TQ_T12_OFFLINE) || tc_zypper_calls () != calls + 2 ||
		   test_packages != 0 || took > ATROPOS_TEST_CASE2_MAX_US)) {
		g_printerr ("check: one limit for wait, refresh and dry run: %lld ms (at most %lld), zypper calls %u (want %u)\n",
			    (long long) (took / 1000), (long long) (ATROPOS_TEST_CASE2_MAX_US / 1000),
			    tc_zypper_calls (), calls + 2);
		ok = FALSE;
	}
	if (g_getenv ("ATROPOS_PK_TEST_TIMES") != NULL)
		g_print ("time: deadline case 2: %lld ms\n", (long long) (took / 1000));
	g_unlink (atropos_path ("/usr/bin/zypper.sleep"));
	calls = tc_zypper_calls ();

	/*
	 * Online, under 1 s left after the refresh: no dry run, T12's time-out
	 * text. The limit is 3.5 s (7 test-seconds of 0.5 s), so the refresh
	 * gets 3 whole seconds whenever it starts, and its 2.6 s always leave
	 * 0.9 s or less. The marker shows that the refresh finished.
	 */
	atropos_test_second_us = G_USEC_PER_SEC / 2;
	atropos_test_check_secs = 7;
	test_write ("/usr/bin/zypper.refresh-sleep", "2.6\n", 0644);
	g_unlink (atropos_path ("/usr/bin/zypper.refresh-done"));
	test_reset ();
	started = g_get_monotonic_time ();
	pk_backend_get_updates (NULL, NULL, 0);
	took = g_get_monotonic_time () - started;
	if (ok && (!tq_error_is (PK_ERROR_ENUM_REPO_NOT_AVAILABLE, TQ_T12_TIMEOUT) || tc_zypper_calls () != calls + 1 ||
		   !g_file_test (atropos_path ("/usr/bin/zypper.refresh-done"), G_FILE_TEST_EXISTS) || took > 4500000)) {
		g_printerr ("check: under 1 s left: %lld ms, zypper calls %u (want %u: no dry run), refresh %s\n",
			    (long long) (took / 1000), tc_zypper_calls (), calls + 1,
			    g_file_test (atropos_path ("/usr/bin/zypper.refresh-done"), G_FILE_TEST_EXISTS) ?
			    "finished" : "did not finish");
		ok = FALSE;
	}
	g_unlink (atropos_path ("/usr/bin/zypper.refresh-sleep"));
	g_unlink (atropos_path ("/usr/bin/zypper.refresh-done"));
	calls = tc_zypper_calls ();

	/* run_check itself with 0.5 s left: nothing starts, and the run reads as timed out. */
	{
		gchar *argv[] = { "/usr/bin/zypper", "--non-interactive", "refresh", NULL };
		AtroposRun run;

		memset (&run, 0xa5, sizeof run);
		if (ok && (run_check (NULL, argv, &run, g_get_monotonic_time () + G_USEC_PER_SEC / 2) ||
			   !run.timed_out || run.exit_code != -1 || tc_zypper_calls () != calls)) {
			g_printerr ("check: run_check with 0.5 s left: timed_out %d, exit %d, zypper calls %u (want %u)\n",
				    run.timed_out, run.exit_code, tc_zypper_calls (), calls);
			ok = FALSE;
		}
	}

	/* The wait alone ends at a deadline before its 45 wait-seconds (450 ms here). */
	atropos_test_second_us = 10000;
	test_reset ();
	test_online = FALSE;
	started = g_get_monotonic_time ();
	wait_for_network (NULL, NULL, started + 100000);
	took = g_get_monotonic_time () - started;
	if (ok && (took < 90000 || took > 300000)) {
		g_printerr ("check: the network wait ignored its deadline: %lld ms\n", (long long) (took / 1000));
		ok = FALSE;
	}
	atropos_test_second_us = G_USEC_PER_SEC;
	atropos_test_check_secs = check_secs;
	atropos_test_wait_divisor = 1;
	test_reset ();
	return ok;
}

/*
 * TQ_S_EULA: the dry run refuses a EULA with exit 4
 * after a complete <install-summary>. That summary is never shown or kept.
 */
static gboolean
tc_eula (void)
{
	gchar *cache;
	gchar *size;
	gchar *cache_after;
	gchar *size_after;
	gboolean same;

	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	tc_get_updates ();
	cache = tc_read (ATROPOS_CACHE_FILE);
	size = tc_read (ATROPOS_SIZE_FILE);
	tc_set_mtime (ATROPOS_CACHE_FILE, tc_now () - 700, FALSE);
	test_write ("/usr/bin/zypper.xml", TQ_S_EULA, 0644);
	test_write ("/usr/bin/zypper.exit", "4\n", 0644);
	tc_get_updates ();
	g_unlink (atropos_path ("/usr/bin/zypper.exit"));
	test_write ("/usr/bin/zypper.xml", TC_XML, 0644);
	cache_after = tc_read (ATROPOS_CACHE_FILE);
	size_after = tc_read (ATROPOS_SIZE_FILE);
	same = g_strcmp0 (cache, cache_after) == 0 && g_strcmp0 (size, size_after) == 0 && cache[0] != '\0';
	g_free (cache);
	g_free (size);
	g_free (cache_after);
	g_free (size_after);
	if (!same || test_packages != 0 || test_error_calls != 1 || test_finished != 1 ||
	    test_error_code != PK_ERROR_ENUM_NO_LICENSE_AGREEMENT ||
	    !g_str_has_prefix (test_error_text, LEAD_CHECK " " BODY_LICENSE))
		TC_FAIL ("EULA dry run (exit 4): cache kept %d, rows %u, %s: %s", same, test_packages,
			 pk_error_enum_to_string (test_error_code), test_error_text);
	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	return TRUE;
}

/* T19 of the row, from the last check. */
static gchar *
tq_row_details (void)
{
	gchar *row[] = { (gchar *) ATROPOS_BUNDLE_NAME ";pending;noarch;slowroll", NULL };

	test_reset ();
	pk_backend_get_details (NULL, NULL, row);
	return g_strdup (test_details_text);
}

static AtroposPkg *
tq_pkg (const gchar *section, const gchar *name, const gchar *edition)
{
	AtroposPkg *pkg = g_new0 (AtroposPkg, 1);

	pkg->section = g_strdup (section);
	pkg->name = g_strdup (name);
	pkg->edition = g_strdup (edition);
	pkg->arch = g_strdup ("noarch");
	pkg->repo = g_strdup ("repo-oss");
	pkg->summary = g_strdup ("S");
	return pkg;
}

/* bundle_description with ATROPOS_DESCRIPTION_MAX set to MAX. */
static gchar *
tq_description (GPtrArray *pkgs, GPtrArray *vendors, gsize max)
{
	gsize old = atropos_test_description_max;
	gchar *text;

	atropos_test_description_max = max;
	text = bundle_description (pkgs, vendors);
	atropos_test_description_max = old;
	return text;
}

#define TQ_V2_T19 TC_INTRO " Now from another publisher: alpha, beta, epsilon, gamma. " \
	"Updated: alpha 1.1-1, beta 1.1-1, delta 1.1-1, gamma 1.1-1. Older version: epsilon 1.0-1."
/* Hand-made: zypper writes names raw, so "<" in a name never comes from zypper itself. */
#define TQ_VENDOR_XML \
	"<?xml version='1.0'?>\n<stream>\n" \
	"<install-summary download-size=\"100\" space-usage-installed=\"200\" packages-to-change=\"2\">\n" \
	"<to-upgrade>\n" \
	"<solvable type=\"package\" name=\"evil&lt;b&gt; &amp; co\" edition=\"2-1\" arch=\"noarch\" repository=\"r\" summary=\"E\"/>\n" \
	"<solvable type=\"package\" name=\"pkg01\" edition=\"2-1\" arch=\"noarch\" repository=\"r\" summary=\"P\"/>\n" \
	"</to-upgrade>\n" \
	"<to-change-vendor>\n" \
	"<solvable type=\"package\" name=\"evil&lt;b&gt; &amp; co\" edition=\"2-1\" arch=\"noarch\" repository=\"r\" summary=\"E\"/>\n" \
	"<solvable type=\"package\" name=\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\" edition=\"2-1\"/>\n" \
	"<solvable type=\"pattern\" name=\"pattern-only\" edition=\"1\"/>\n" \
	"<solvable type=\"package\" name=\"pkg01\" edition=\"2-1\"/>\n" \
	"<solvable type=\"package\" name=\"pkg01\" edition=\"2-1\" arch=\"i586\"/>\n" \
	"<solvable type=\"package\" name=\"pkg02\"/><solvable type=\"package\" name=\"pkg03\"/>\n" \
	"<solvable type=\"package\" name=\"pkg04\"/><solvable type=\"package\" name=\"pkg05\"/>\n" \
	"<solvable type=\"package\" name=\"pkg06\"/><solvable type=\"package\" name=\"pkg07\"/>\n" \
	"<solvable type=\"package\" name=\"pkg08\"/><solvable type=\"package\" name=\"pkg09\"/>\n" \
	"<solvable type=\"package\" name=\"pkg10\"/>\n" \
	"</to-change-vendor>\n" \
	"</install-summary>\n</stream>\n"
#define TQ_VENDOR_T19 TC_INTRO " Now from another publisher: evil\u2039b> & co, " \
	"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\u2026, pkg01, pkg02, pkg03, " \
	"pkg04, pkg05, pkg06, pkg07, pkg08 and 2 more. Updated: evil\u2039b> & co 2-1, pkg01 2-1."

/* T19's vendor sentence and its length cap. */
static gboolean
tc_vendor (void)
{
	gchar *text;
	gchar *id;
	GPtrArray *cached;
	GPtrArray *vendors = NULL;
	GPtrArray *pkgs;
	guint64 download = 0;
	guint64 installed = 0;
	gboolean ok;

	/* TQ_S_VENDOR_V2 through the check and the details page: the sentence first, the row unchanged. */
	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	test_write ("/usr/bin/zypper.xml", TQ_S_VENDOR_V2, 0644);
	tc_get_updates ();
	cached = read_cache ();
	id = g_strdup (test_package_id);
	text = tq_row_details ();
	ok = g_strcmp0 (text, TQ_V2_T19) == 0 && g_strcmp0 (id, ATROPOS_BUNDLE_NAME ";5 packages;noarch;slowroll") == 0 &&
		cached != NULL && cached->len == 5;
	if (!ok)
		TC_FAIL ("recorded vendor change: row \"%s\", %u cached, T19:\n  %s\n  want: %s", id,
			 cached != NULL ? cached->len : 0, text, TQ_V2_T19);
	g_free (text);
	g_free (id);
	g_ptr_array_free (cached, TRUE);

	/* The next check without a vendor change: no sentence, and the old list is gone. */
	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	test_write ("/usr/bin/zypper.xml", TC_XML, 0644);
	tc_get_updates ();
	text = tq_row_details ();
	if (g_strcmp0 (text, TC_INTRO " Updated: bash 5.2-1.1, glibc 2.44-4.1. New: newpkg 1-1. "
		       "Removed: oldpkg 1-1. Older version: olderpkg 0.9-1. Reinstalled: samepkg 2-1.") != 0 ||
	    g_file_test (atropos_path (ATROPOS_VENDOR_FILE), G_FILE_TEST_EXISTS))
		TC_FAIL ("no vendor change still has a sentence: %s", text);
	g_free (text);

	/* "<" and "&" as text, a pattern skipped, a duplicate once, a name cut to 64 bytes, at most 10. */
	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	test_write ("/usr/bin/zypper.xml", TQ_VENDOR_XML, 0644);
	tc_get_updates ();
	test_write ("/usr/bin/zypper.xml", TC_XML, 0644);
	text = tq_row_details ();
	if (g_strcmp0 (text, TQ_VENDOR_T19) != 0 || strchr (text, '<') != NULL)
		TC_FAIL ("vendor names:\n  %s\n  want: %s", text, TQ_VENDOR_T19);
	g_free (text);
	pkgs = parse_dry_run (TQ_VENDOR_XML, NULL, &download, &installed, &vendors);
	ok = pkgs != NULL && pkgs->len == 2 && vendors->len == 12 && download == 100 && installed == 200 &&
		strlen (g_ptr_array_index (vendors, 1)) == 64;
	if (!ok)
		TC_FAIL ("vendor parse: %u packages, %u names", pkgs != NULL ? pkgs->len : 0,
			 vendors != NULL ? vendors->len : 0);
	g_ptr_array_free (pkgs, TRUE);
	/* A vendor entry never becomes a package row (the row's count, id and Resolve), even nested. */
	{
		GPtrArray *nested_vendors = NULL;
		GPtrArray *nested = parse_dry_run ("<stream><install-summary><to-upgrade>"
						   "<solvable type=\"package\" name=\"a\" edition=\"2-1\"/>"
						   "<to-change-vendor><solvable type=\"package\" name=\"b\"/></to-change-vendor>"
						   "</to-upgrade></install-summary></stream>", NULL, NULL, NULL, &nested_vendors);

		ok = nested != NULL && nested->len == 1 && nested_vendors->len == 1 &&
			g_strcmp0 (g_ptr_array_index (nested_vendors, 0), "b") == 0;
		if (nested != NULL)
			g_ptr_array_free (nested, TRUE);
		if (nested_vendors != NULL)
			g_ptr_array_free (nested_vendors, TRUE);
		if (!ok)
			TC_FAIL ("a nested vendor entry became a package row");
	}
	/* <to-change-vendor> before the package lists: its names end at its end tag. */
	{
		GPtrArray *first_vendors = NULL;
		GPtrArray *first = parse_dry_run ("<stream><install-summary>"
						  "<to-change-vendor><solvable type=\"package\" name=\"v\"/></to-change-vendor>"
						  "<to-upgrade><solvable type=\"package\" name=\"a\" edition=\"2-1\"/>"
						  "<solvable type=\"package\" name=\"b\" edition=\"2-1\"/></to-upgrade>"
						  "<to-install><solvable type=\"package\" name=\"c\" edition=\"1-1\"/></to-install>"
						  "</install-summary></stream>", NULL, NULL, NULL, &first_vendors);

		ok = first != NULL && first->len == 3 && first_vendors != NULL && first_vendors->len == 1 &&
			g_strcmp0 (g_ptr_array_index (first_vendors, 0), "v") == 0;
		if (first != NULL)
			g_ptr_array_free (first, TRUE);
		if (first_vendors != NULL)
			g_ptr_array_free (first_vendors, TRUE);
		if (!ok)
			TC_FAIL ("a vendor list before the package lists took the packages");
	}
	/* A vendor-changes file changed by hand is checked again when read: text, 64 bytes, once. */
	{
		gchar *long_name = g_strnfill (100, 'x');
		gchar *file = g_strdup_printf ("evil<b>bold</b>\nevil<b>bold</b>\n%s\n\n", long_name);
		GPtrArray *read;

		test_write (ATROPOS_VENDOR_FILE, file, 0644);
		read = read_vendors ();
		ok = read->len == 2 && g_strcmp0 (g_ptr_array_index (read, 0), "evil\u2039b>bold\u2039/b>") == 0 &&
			strlen (g_ptr_array_index (read, 1)) == 64;
		if (!ok)
			g_printerr ("check: read_vendors: %u names, first \"%s\"\n", read->len,
				    read->len > 0 ? (const gchar *) g_ptr_array_index (read, 0) : "");
		g_ptr_array_free (read, TRUE);
		g_free (file);
		g_free (long_name);
		g_unlink (atropos_path (ATROPOS_VENDOR_FILE));
		if (!ok)
			return FALSE;
	}
	/* Exactly ten names: no "and N more". */
	g_ptr_array_set_size (vendors, 10);
	text = vendor_sentence (vendors);
	g_ptr_array_free (vendors, TRUE);
	if (!g_str_has_suffix (text, ", pkg07, pkg08.") || strstr (text, "more") != NULL)
		TC_FAIL ("ten vendor names: %s", text);
	g_free (text);
	g_unlink (atropos_path (ATROPOS_CACHE_FILE));

	/* A short test cap: the cut at its last whole entry, N of all sections. */
	{
		static const gsize intro = sizeof TC_INTRO - 1;
		static const struct {
			gsize max;
			gboolean vendor;
			const gchar *want;
		} cases[] = {
			{ 48, FALSE, TC_INTRO " Updated: a 1, b 2, c 3. New: n 1. Removed: r 1." },	/* exactly fits */
			{ 47, FALSE, TC_INTRO " Updated: a 1, b 2, c 3. New: n 1 and 1 more." },
			{ 44, FALSE, TC_INTRO " Updated: a 1, b 2, c 3 and 2 more." },		/* at a section's end */
			{ 34, FALSE, TC_INTRO " Updated: a 1, b 2 and 3 more." },
			{ 30, FALSE, TC_INTRO " Updated: a 1, b 2 and 3 more." },
			{ 29, FALSE, TC_INTRO " Updated: a 1 and 4 more." },
			/* The vendor sentence is always whole; the sections share the rest. */
			{ 31 + 34, TRUE, TC_INTRO " Now from another publisher: x." " Updated: a 1, b 2 and 3 more." },
		};
		GPtrArray *small = g_ptr_array_new_with_free_func ((GDestroyNotify) atropos_pkg_free);
		GPtrArray *one = g_ptr_array_new_with_free_func (g_free);

		g_ptr_array_add (small, tq_pkg ("upgrade", "a", "1"));
		g_ptr_array_add (small, tq_pkg ("remove", "r", "1"));
		g_ptr_array_add (small, tq_pkg ("upgrade", "b", "2"));
		g_ptr_array_add (small, tq_pkg ("install", "n", "1"));
		g_ptr_array_add (small, tq_pkg ("upgrade", "c", "3"));
		g_ptr_array_add (one, g_strdup ("x"));
		for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
			text = tq_description (small, cases[i].vendor ? one : NULL, intro + cases[i].max);
			ok = g_strcmp0 (text, cases[i].want) == 0 && strlen (text) <= intro + cases[i].max;
			if (!ok)
				g_printerr ("check: T19 cap %zu:\n  %s\n  want: %s\n", intro + cases[i].max, text, cases[i].want);
			g_free (text);
			if (!ok)
				return FALSE;
		}
		/*
		 * The whole text fits: shown whole, although after "a 1" the
		 * room for " and 2 more." was not left (the cut pass alone
		 * would give " Updated: a 1 and 3 more.").
		 */
		{
			GPtrArray *four = g_ptr_array_new_with_free_func ((GDestroyNotify) atropos_pkg_free);

			g_ptr_array_add (four, tq_pkg ("upgrade", "a", "1"));
			g_ptr_array_add (four, tq_pkg ("upgrade", "b", "2"));
			g_ptr_array_add (four, tq_pkg ("upgrade", "c", "3"));
			g_ptr_array_add (four, tq_pkg ("upgrade", "d", "4"));
			text = tq_description (four, NULL, intro + 29);
			ok = g_strcmp0 (text, TC_INTRO " Updated: a 1, b 2, c 3, d 4.") == 0;
			g_ptr_array_free (four, TRUE);
			if (!ok)
				TC_FAIL ("T19 that fits exactly was cut: %s", text);
			g_free (text);
		}
		/* Not even one entry fits: the whole text is cut, the vendor sentence still whole. */
		g_ptr_array_add (small, tq_pkg ("upgrade", "a", "1"));
		g_ptr_array_insert (small, 0, tq_pkg ("upgrade", "a-name-much-longer-than-the-room-left", "1"));
		text = tq_description (small, one, intro + 31 + 30);
		ok = strlen (text) <= intro + 61 && g_str_has_prefix (text, TC_INTRO " Now from another publisher: x.") &&
			g_str_has_suffix (text, "\u2026");
		if (!ok)
			TC_FAIL ("T19 cap without room for one entry: %s", text);
		g_free (text);
		g_ptr_array_free (small, TRUE);
		g_ptr_array_free (one, TRUE);
	}

	/* The real cap through the check: 805 packages, 14 vendor changes. */
	{
		GString *xml = g_string_new ("<?xml version='1.0'?>\n<stream>\n<install-summary download-size=\"1\">\n<to-upgrade>\n");
		guint listed;
		guint more = 0;
		const gchar *tail;

		for (guint i = 0; i < 805; i++)
			g_string_append_printf (xml, "<solvable type=\"package\" name=\"libexample-component%03u\" "
						"edition=\"1.2.3-150700.%u.1\" arch=\"x86_64\" repository=\"repo-oss\" "
						"summary=\"S\"/>\n", i, i);
		g_string_append (xml, "</to-upgrade>\n<to-change-vendor>\n");
		for (guint i = 0; i < 14; i++)
			g_string_append_printf (xml, "<solvable type=\"package\" name=\"libexample-component%03u\"/>\n", i);
		g_string_append (xml, "</to-change-vendor>\n</install-summary>\n</stream>\n");
		g_unlink (atropos_path (ATROPOS_CACHE_FILE));
		test_write ("/usr/bin/zypper.xml", xml->str, 0644);
		g_string_free (xml, TRUE);
		tc_get_updates ();
		test_write ("/usr/bin/zypper.xml", TC_XML, 0644);
		text = tq_row_details ();
		listed = 1;
		for (const gchar *p = strstr (text, " Updated: "); p != NULL && (p = strstr (p, ", ")) != NULL; p += 2)
			listed++;
		tail = g_strrstr (text, " and ");
		if (tail != NULL)
			more = (guint) g_ascii_strtoull (tail + 5, NULL, 10);
		/* 4000 bytes, written out so that a changed limit shows here. */
		ok = atropos_test_description_max == 4000 && strlen (text) <= 4000 &&
			strlen (text) + strlen (", libexample-component000 1.2.3-150700.100.1") > 4000 &&
			g_str_has_prefix (text, TC_INTRO " Now from another publisher: libexample-component000, "
					  "libexample-component001, libexample-component002, libexample-component003, "
					  "libexample-component004, libexample-component005, libexample-component006, "
					  "libexample-component007, libexample-component008, libexample-component009 "
					  "and 4 more. Updated: libexample-component000 1.2.3-150700.0.1, ") &&
			tail != NULL && g_str_has_suffix (text, " more.") && listed + more == 805 && more > 0;
		if (!ok)
			TC_FAIL ("T19 of 805 packages: %zu bytes, %u listed, %u more:\n%s", strlen (text), listed, more, text);
		g_free (text);
		g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	}
	return TRUE;
}

/* The details link, the license stays "unknown". */
static gboolean
tc_details_link (void)
{
	gchar *bash[] = { "bash;5.2-1.1;x86_64;repo-oss", NULL };
	gchar *text;

	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	tc_get_updates ();
	text = tq_row_details ();
	g_free (text);
	if (g_strcmp0 (test_details_url, "https://github.com/ahjolinna/AtropOS-Linux") != 0 ||
	    g_strcmp0 (test_details_license, "unknown") != 0)
		TC_FAIL ("row details: url \"%s\", license \"%s\"", test_details_url, test_details_license);
	test_reset ();
	pk_backend_get_details (NULL, NULL, bash);
	if (g_strcmp0 (test_details_url, "https://github.com/ahjolinna/AtropOS-Linux") != 0 ||
	    g_strcmp0 (test_details_license, "unknown") != 0)
		TC_FAIL ("package details: url \"%s\", license \"%s\"", test_details_url, test_details_license);
	return TRUE;
}

/* Hand-made mountinfo lines (proc(5)): ID, parent, major:minor, root, mount point, options, optional fields, -, type, source, options. */
#define TQ_MI_ROOT "22 1 0:21 /@/.snapshots/32/snapshot / ro,relatime shared:1 - btrfs /dev/vda2 ro,subvol=/@/.snapshots/32/snapshot\n"
#define TQ_MI_BOOT_VFAT "45 22 252:1 / /boot rw,relatime shared:30 - vfat /dev/vda1 rw,fmask=0077,dmask=0077\n"
#define TQ_MI_USB "120 30 8:17 / /run/media/tester/USB\\040STICK rw,nosuid,nodev,relatime shared:70 - vfat /dev/sdb1 rw,uid=1000\n"

/* The ESP's mount point for this stand-in mountinfo. */
static gboolean
tq_esp_is (const gchar *mountinfo, const gchar *want)
{
	const gchar *got;

	test_write (ATROPOS_MOUNTINFO, mountinfo, 0644);
	got = esp_mount_point ();
	if (g_strcmp0 (got, want) != 0) {
		g_printerr ("check: ESP %s, want %s, in:\n%s", got != NULL ? got : "(none)",
			    want != NULL ? want : "(none)", mountinfo);
		return FALSE;
	}
	return TRUE;
}

/*
 * Update All with FREE as the file systems and MOUNTINFO (NULL: none).
 * TRUE when transactional-update ran.
 */
static gboolean
tq_update (const AtroposTestFree *free_list, const gchar *mountinfo)
{
	gchar *ids[] = { (gchar *) TC_ROW_ID, NULL };
	gchar *calls;
	gboolean ran;

	g_unlink (atropos_path ("/usr/sbin/transactional-update.calls"));
	if (mountinfo != NULL)
		test_write (ATROPOS_MOUNTINFO, mountinfo, 0644);
	else
		g_unlink (atropos_path (ATROPOS_MOUNTINFO));
	atropos_test_free = free_list;
	atropos_test_free_calls = 0;
	test_reset ();
	pk_backend_update_packages (NULL, NULL, 0, ids);
	atropos_test_free = NULL;
	calls = tc_read ("/usr/sbin/transactional-update.calls");
	ran = calls[0] != '\0';
	g_free (calls);
	return ran;
}

/* The update ran and finished without an error. */
static gboolean
tq_ran (gboolean ran, const gchar *name)
{
	if (!ran || test_error_calls != 0 || test_finished != 1) {
		g_printerr ("check: %s: transactional-update ran %d, %s: %s\n", name, ran,
			    pk_error_enum_to_string (test_error_code), test_error_text);
		return FALSE;
	}
	return TRUE;
}

/* Refused with T24 (TEXT, whole) before transactional-update started. */
static gboolean
tq_refused (gboolean ran, const gchar *name, const gchar *text)
{
	if (ran || !tq_error_is (PK_ERROR_ENUM_NO_SPACE_ON_DEVICE, text)) {
		g_printerr ("check: %s: transactional-update ran %d\n", name, ran);
		return FALSE;
	}
	return TRUE;
}

#define TQ_GIB ((guint64) 1024 * 1024 * 1024)
#define TQ_MIB ((guint64) 1024 * 1024)
/* download 1.3 GiB, installed 2.0 GiB: need 1.3 + 1.0 + 1.0 (margin) = 3543348019 bytes, "3.3 GiB". */
#define TQ_SIZES "1395864371\n2147483648\n"
#define TQ_NEED ((guint64) 3543348019)
#define TQ_T24_ROOT(sh, nd, fr) "The update was not installed, and nothing on this computer was changed. " \
	"There is not enough free space on the disk for this update. Free up at least " sh ", for " \
	"example by emptying the Trash, deleting large files you no longer need or removing apps you " \
	"no longer use, then try again. Details: the update needs about " nd ", and the disk has " \
	fr " free"
#define TQ_T24_ESP(fr) "the EFI system partition needs 32.0 MiB free and has " fr " free."
#define TQ_T24_BOOT(fr) "The update was not installed, and nothing on this computer was changed. " \
	"The small part of the disk that the computer starts from is too full for the new start-up " \
	"files in this update. Emptying the Trash or removing apps does not free space there. Copy " \
	"this text and report it to AtropOS. Details: " TQ_T24_ESP (fr)

/* Free space before Update All: space_check for the root and the ESP. */
static gboolean
tc_space (void)
{
	const AtroposTestFree root_short[] = {
		{ "/", 1181116007, 100 * TQ_GIB }, { "/boot", 300 * TQ_MIB, TQ_GIB }, { NULL, 0, 0 },
	};
	const AtroposTestFree root_up[] = { { "/", 1181116006, 100 * TQ_GIB }, { NULL, 0, 0 } };
	const AtroposTestFree root_exact[] = { { "/", TQ_NEED, 100 * TQ_GIB }, { NULL, 0, 0 } };
	const AtroposTestFree root_one_less[] = { { "/", TQ_NEED - 1, 100 * TQ_GIB }, { NULL, 0, 0 } };
	const AtroposTestFree root_whole[] = { { "/", 1181116007, TQ_NEED }, { NULL, 0, 0 } };
	const AtroposTestFree root_small_fs[] = { { "/", 1181116007, TQ_NEED - 1 }, { NULL, 0, 0 } };
	const AtroposTestFree no_root[] = { { "/boot", 300 * TQ_MIB, TQ_GIB }, { NULL, 0, 0 } };
	const AtroposTestFree esp_full[] = {
		{ "/", 100 * TQ_GIB, 200 * TQ_GIB }, { "/boot", 20 * TQ_MIB, TQ_GIB }, { NULL, 0, 0 },
	};
	const AtroposTestFree esp_exact[] = {
		{ "/", 100 * TQ_GIB, 200 * TQ_GIB }, { "/boot", 32 * TQ_MIB, TQ_GIB }, { NULL, 0, 0 },
	};
	const AtroposTestFree esp_one_less[] = {
		{ "/", 100 * TQ_GIB, 200 * TQ_GIB }, { "/boot", 32 * TQ_MIB - 1, TQ_GIB }, { NULL, 0, 0 },
	};
	const AtroposTestFree both_full[] = {
		{ "/", 1181116007, 100 * TQ_GIB }, { "/boot", 20 * TQ_MIB, TQ_GIB }, { NULL, 0, 0 },
	};
	const AtroposTestFree half_gib[] = { { "/", 512 * TQ_MIB, 100 * TQ_GIB }, { NULL, 0, 0 } };
	const AtroposTestFree one_gib[] = { { "/", TQ_GIB, 100 * TQ_GIB }, { NULL, 0, 0 } };
	const AtroposTestFree efi_and_boot[] = {
		{ "/", 100 * TQ_GIB, 200 * TQ_GIB }, { "/efi", 300 * TQ_MIB, TQ_GIB }, { "/boot", 20 * TQ_MIB, TQ_GIB },
		{ NULL, 0, 0 },
	};
	const gchar *esp = TQ_MI_ROOT TQ_MI_BOOT_VFAT;
	gchar *sizes;

	/* FREE is rounded down: never more than there is. */
	{
		static const struct {
			guint64 bytes;
			const gchar *want;
		} down[] = {
			{ 0, "0 bytes" }, { 1023, "1023 bytes" }, { 1024, "1.0 KiB" },
			{ 32 * TQ_MIB - 1, "31.9 MiB" }, { 32 * TQ_MIB, "32.0 MiB" },
			{ TQ_GIB - 1, "1023.9 MiB" }, { TQ_NEED - 1, "3.2 GiB" }, { 1181116007, "1.1 GiB" },
		};

		for (guint i = 0; i < G_N_ELEMENTS (down); i++) {
			gchar *want = tq_sizes (down[i].want);
			gboolean same;

			sizes = size_text_down (down[i].bytes);
			same = g_strcmp0 (sizes, want) == 0;
			if (!same)
				g_printerr ("check: size_text_down (%" G_GUINT64_FORMAT ") = \"%s\", want \"%s\"\n",
					    down[i].bytes, sizes, want);
			g_free (sizes);
			g_free (want);
			if (!same)
				return FALSE;
		}
		sizes = size_text_down (G_MAXUINT64);
		if (sizes == NULL || *sizes == '\0')
			TC_FAIL ("size_text_down (G_MAXUINT64) is empty");
		g_free (sizes);
	}

	test_write (ATROPOS_SIZE_FILE, TQ_SIZES, 0644);
	/* The root below the limit, the ESP fine: T24 for the disk; both measured. */
	if (!tq_refused (tq_update (root_short, esp), "root below the limit",
			 TQ_T24_ROOT ("2.2 GiB", "3.3 GiB", "1.1 GiB") ".") || atropos_test_free_calls != 2)
		return FALSE;
	/* SHORT is rounded up: 2.2 GiB and one byte is "2.3 GiB" (nearest would say 2.2);
	 * FREE is rounded down: one byte below 1.1 GiB is "1.0 GiB". */
	if (!tq_refused (tq_update (root_up, NULL), "SHORT rounded up", TQ_T24_ROOT ("2.3 GiB", "3.3 GiB", "1.0 GiB") "."))
		return FALSE;
	/* Exactly the need is enough; one byte less is not. */
	if (!tq_ran (tq_update (root_exact, esp), "root exactly at the limit") ||
	    !tq_refused (tq_update (root_one_less, esp), "root one byte below", TQ_T24_ROOT ("1 byte", "3.3 GiB", "3.2 GiB") "."))
		return FALSE;
	/* A need as large as the whole file system still refuses; a larger one never does. */
	if (!tq_refused (tq_update (root_whole, NULL), "need = the file system",
			 TQ_T24_ROOT ("2.2 GiB", "3.3 GiB", "1.1 GiB") ".") ||
	    !tq_ran (tq_update (root_small_fs, NULL), "need above the file system"))
		return FALSE;
	/* statvfs of the root fails: no refusal. */
	if (!tq_ran (tq_update (no_root, esp), "no statvfs for the root"))
		return FALSE;

	/* The ESP below 32 MiB, for every update: with a kernel update and without. */
	if (!tq_refused (tq_update (esp_full, esp), "ESP full", TQ_T24_BOOT ("20.0 MiB")))
		return FALSE;
	test_write (ATROPOS_CACHE_FILE, "upgrade\tkernel-default\t6.18.68-1.1\tx86_64\trepo-oss\tThe kernel\n", 0644);
	if (!tq_refused (tq_update (esp_full, esp), "ESP full, kernel update", TQ_T24_BOOT ("20.0 MiB")))
		return FALSE;
	g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	if (!tq_ran (tq_update (esp_exact, esp), "ESP at exactly 32 MiB") ||
	    !tq_refused (tq_update (esp_one_less, esp), "ESP one byte below 32 MiB", TQ_T24_BOOT ("31.9 MiB")))
		return FALSE;
	/* Both: the disk first, the ESP as a second Details item. */
	if (!tq_refused (tq_update (both_full, esp), "root and ESP",
			 TQ_T24_ROOT ("2.2 GiB", "3.3 GiB", "1.1 GiB") " \u2022 " TQ_T24_ESP ("20.0 MiB")))
		return FALSE;
	/* No ESP (a USB stick's vfat does not count), no mountinfo, an ESP statvfs cannot measure. */
	if (!tq_ran (tq_update (esp_full, TQ_MI_ROOT TQ_MI_USB), "a USB vfat only") || atropos_test_free_calls != 1 ||
	    !tq_ran (tq_update (esp_full, NULL), "no mountinfo") || atropos_test_free_calls != 1 ||
	    !tq_ran (tq_update (root_exact, esp), "no statvfs for the ESP") || atropos_test_free_calls != 2)
		return FALSE;
	/* An autofs mount on top of the ESP is never measured (statvfs would mount it). */
	if (!tq_ran (tq_update (esp_full, TQ_MI_ROOT TQ_MI_BOOT_VFAT
				"46 45 0:50 / /boot rw,relatime shared:31 - autofs systemd-1 rw,fd=50\n"), "autofs on the ESP") ||
	    atropos_test_free_calls != 1)
		return FALSE;
	/* /efi comes before /boot (bootctl's order). */
	if (!tq_ran (tq_update (efi_and_boot, TQ_MI_ROOT TQ_MI_BOOT_VFAT
				"47 22 252:3 / /efi rw,relatime - vfat /dev/vda3 rw\n"), "/efi before /boot"))
		return FALSE;

	/* An unknown installed size (a size file of the version before): the download and the margin. */
	test_write (ATROPOS_SIZE_FILE, "1395864371\n", 0644);
	if (!tq_refused (tq_update (root_short, NULL), "no installed size", TQ_T24_ROOT ("1.2 GiB", "2.3 GiB", "1.1 GiB") "."))
		return FALSE;
	/* No size cached (a forced refresh deleted it): the margin alone. */
	g_unlink (atropos_path (ATROPOS_SIZE_FILE));
	if (!tq_refused (tq_update (half_gib, NULL), "no size cached", TQ_T24_ROOT ("512.0 MiB", "1.0 GiB", "512.0 MiB") ".") ||
	    !tq_ran (tq_update (one_gib, NULL), "no size cached, 1 GiB free"))
		return FALSE;
	/* Sizes that would wrap saturate: a need beyond the file system refuses nothing. */
	test_write (ATROPOS_SIZE_FILE, "18446744073709551615\n0\n", 0644);
	if (!tq_ran (tq_update (half_gib, NULL), "a download size that would wrap"))
		return FALSE;
	/* An installed size that is no number, or below 0, is 0. */
	test_write (ATROPOS_SIZE_FILE, "0\nabc\n", 0644);
	if (!tq_refused (tq_update (half_gib, NULL), "an installed size that is no number",
			 TQ_T24_ROOT ("512.0 MiB", "1.0 GiB", "512.0 MiB") "."))
		return FALSE;
	test_write (ATROPOS_SIZE_FILE, "0\n-5\n", 0644);
	if (!tq_refused (tq_update (half_gib, NULL), "an installed size below 0",
			 TQ_T24_ROOT ("512.0 MiB", "1.0 GiB", "512.0 MiB") "."))
		return FALSE;

	/* The sizes come from the dry run (TQ_S_SIZE_S1: 3 MiB installed), negative or no number is 0. */
	{
		static const struct {
			const gchar *xml;
			const gchar *want;
		} cases[] = {
			{ TQ_S_SIZE_S1, "3152385\n3145728\n" },
			{ "<stream><install-summary download-size=\"5\" space-usage-installed=\"-2097152\">"
			  "<to-upgrade><solvable type=\"package\" name=\"a\"/></to-upgrade></install-summary></stream>", "5\n0\n" },
			{ "<stream><install-summary download-size=\"5\" space-usage-installed=\"12abc\">"
			  "<to-upgrade><solvable type=\"package\" name=\"a\"/></to-upgrade></install-summary></stream>", "5\n0\n" },
			{ "<stream><install-summary download-size=\"5\">"
			  "<to-upgrade><solvable type=\"package\" name=\"a\"/></to-upgrade></install-summary></stream>", "5\n0\n" },
		};

		for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
			g_unlink (atropos_path (ATROPOS_CACHE_FILE));
			test_write ("/usr/bin/zypper.xml", cases[i].xml, 0644);
			tc_get_updates ();
			sizes = tc_read (ATROPOS_SIZE_FILE);
			if (g_strcmp0 (sizes, cases[i].want) != 0 || test_packages != 1)
				TC_FAIL ("cached sizes \"%s\", want \"%s\"", sizes, cases[i].want);
			g_free (sizes);
		}
		test_write ("/usr/bin/zypper.xml", TC_XML, 0644);
		g_unlink (atropos_path (ATROPOS_CACHE_FILE));
	}
	/* The recorded sizes through Update All: 3152385 + 3145728 / 2 + 1 GiB = 1078467073 bytes. */
	{
		const AtroposTestFree s1_short[] = { { "/", 1078467072, 100 * TQ_GIB }, { NULL, 0, 0 } };
		const AtroposTestFree s1_fits[] = { { "/", 1078467073, 100 * TQ_GIB }, { NULL, 0, 0 } };

		test_write (ATROPOS_SIZE_FILE, "3152385\n3145728\n", 0644);
		if (!tq_ran (tq_update (s1_fits, NULL), "recorded sizes, enough") ||
		    !tq_refused (tq_update (s1_short, NULL), "recorded sizes, one byte short",
				 TQ_T24_ROOT ("1 byte", "1.0 GiB", "1.0 GiB") "."))
			return FALSE;
	}

	/* The ESP lookup: exact mount points, the last entry, vfat only, never autofs. */
	if (!tq_esp_is (TQ_MI_ROOT TQ_MI_BOOT_VFAT, "/boot") ||
	    !tq_esp_is (TQ_MI_ROOT "45 22 252:1 / /boot rw,relatime - vfat /dev/vda1 rw\n", "/boot") ||
	    !tq_esp_is (TQ_MI_ROOT "45 22 252:1 / /boot rw,relatime shared:30 master:1 - vfat /dev/vda1 rw\n", "/boot") ||
	    !tq_esp_is (TQ_MI_ROOT TQ_MI_USB, NULL) ||
	    !tq_esp_is (TQ_MI_ROOT "50 22 8:1 / /boot\\040x rw - vfat /dev/sdc1 rw\n", NULL) ||
	    !tq_esp_is (TQ_MI_ROOT "50 22 8:1 / /boot/efi/x rw - vfat /dev/sdc1 rw\n", NULL) ||
	    /* vfat under, something else on top: a path there reaches the top. And the reverse. */
	    !tq_esp_is (TQ_MI_ROOT TQ_MI_BOOT_VFAT "46 45 0:40 / /boot rw - tmpfs tmpfs rw\n", NULL) ||
	    !tq_esp_is (TQ_MI_ROOT "44 22 0:40 / /boot rw - tmpfs tmpfs rw\n" TQ_MI_BOOT_VFAT, "/boot") ||
	    /* An automount: skipped; once mounted, the vfat on top counts. */
	    !tq_esp_is (TQ_MI_ROOT "40 22 0:50 / /efi rw shared:2 - autofs systemd-1 rw\n" TQ_MI_BOOT_VFAT, "/boot") ||
	    !tq_esp_is (TQ_MI_ROOT "40 22 0:50 / /efi rw shared:2 - autofs systemd-1 rw\n"
			"41 40 252:3 / /efi rw shared:3 - vfat /dev/vda3 rw\n", "/efi") ||
	    /* bootctl's order: /efi, /boot, /boot/efi. */
	    !tq_esp_is (TQ_MI_ROOT "60 22 252:4 / /boot/efi rw - vfat /dev/vda4 rw\n"
			"61 22 252:3 / /efi rw - vfat /dev/vda3 rw\n", "/efi") ||
	    !tq_esp_is (TQ_MI_ROOT "59 22 0:21 /@/boot /boot rw - btrfs /dev/vda2 rw\n"
			"60 59 252:4 / /boot/efi rw - vfat /dev/vda4 rw\n", "/boot/efi") ||
	    /* Octal escapes and broken lines elsewhere do not move the fields. */
	    !tq_esp_is ("stand-in\n" TQ_MI_USB "x y z\n" TQ_MI_ROOT TQ_MI_BOOT_VFAT "1 2 3 4 /efi 6 -\n", "/boot") ||
	    !tq_esp_is ("", NULL))
		return FALSE;
	g_unlink (atropos_path (ATROPOS_MOUNTINFO));
	g_unlink (atropos_path (ATROPOS_SIZE_FILE));
	test_reset ();
	return TRUE;
}

static gboolean
test_check (void)
{
	guint check_secs = atropos_test_check_secs;
	gchar *no_bus;
	gboolean ok;

	if (test_root_new () == NULL) {
		g_printerr ("check: no test root\n");
		return FALSE;
	}
	/* RestartSchedule must not reach a real system bus from a test. */
	no_bus = g_strdup_printf ("unix:path=%s/no-system-bus", atropos_test_root);
	g_setenv ("DBUS_SYSTEM_BUS_ADDRESS", no_bus, TRUE);
	g_free (no_bus);
	g_clear_pointer (&atropos_rpm_text, g_free);
	ok = tc_standins () && tc_parse () && tc_check_and_cache () && tc_check_argv () &&
		tc_resolve () && tc_rows () && tc_notify () && tc_deadline () && tc_eula () &&
		tc_vendor () && tc_details_link () && tc_space () && tc_check_argv ();
	/* Back to the guard's address, never to an unset (real) bus. */
	test_buses_reset ();
	g_clear_pointer (&atropos_rpm_text, g_free);
	atropos_test_check_secs = check_secs;
	atropos_test_second_us = G_USEC_PER_SEC;
	test_account_uid = 0;
	test_root_free ();
	test_reset ();
	return ok;
}









/* String entry points for the tests below. */
static PkErrorEnum
zypper_error_code (gint exit_code, const gchar *text)
{
	AtroposLog *log = log_parse (text);
	PkErrorEnum code = log_error_code (log, exit_code);

	log_free (log);
	return code;
}

/* The update's text for this log. */
static gchar *
friendly_failure_text (const gchar *text, gint exit_code)
{
	AtroposLog *log = log_parse (text);
	gchar *shown = log_failure_text (log, exit_code, LEAD_UPDATE);

	log_free (log);
	return shown;
}

/* The missing-download text, or NULL when the log has no failed download. */
static gchar *
t_missing (const gchar *text)
{
	AtroposLog *log = log_parse (text);
	gchar *shown = has_hard_404 (log) ? missing_download_text (log, LEAD_UPDATE) : NULL;

	log_free (log);
	return shown;
}

static gchar *
t_plain (const gchar *text)
{
	AtroposLog *log = log_parse (text);
	gchar *shown = plain_reason_text (log, LEAD_UPDATE);

	log_free (log);
	return shown;
}

static gchar *
t_last_reason (const gchar *text)
{
	AtroposLog *log = log_parse (text);
	gchar *shown = last_reason_line (log);

	log_free (log);
	return shown;
}

static gint
t_exit (const gchar *text, gint fallback)
{
	AtroposLog *log = log_parse (text);
	gint code = embedded_command_exit (log, fallback);

	log_free (log);
	return code;
}

/* The texts, word for word. */
#define T_U "The update was not installed, and nothing on this computer was changed. "
#define T_C "Could not check for updates. Nothing was changed. "
#define T1_BODY "Some files of this update are not on the update server yet. This happens " \
	"while new updates are being published. Try again in an hour or two. Details: "
#define T2_BODY "A package in this update has a license that must be accepted first, and " \
	"Discover cannot ask you. To accept it, open Konsole, run sudo transactional-update " \
	"--interactive dup, answer yes to the license, then restart the computer."
#define T3_BODY "Two packages in this update contain the same file. This is a fault in the " \
	"update, not on your computer, so trying again will fail until a fixed update is " \
	"published. Check again in a day or two."
#define T4_BODY "A package failed while it was being set up. Try again later. If it fails " \
	"again, report it to AtropOS."
#define T5_BODY "The disk is full. Free some space, for example by emptying the Trash or " \
	"removing apps you no longer use, then try again."
#define T6_BODY "A package in the update needs another package that is not available. This " \
	"usually fixes itself within a day while updates are being published, so try again " \
	"later. If it lasts more than two days, report it to AtropOS. Details: "
#define T6_ORPHAN "Some installed packages are no longer offered by any update server, so " \
	"the update cannot replace them. Report it to AtropOS. Details: "
#define T7_BODY "The updater stopped with an error. Try again later. If it happens again, " \
	"copy this text and report it to AtropOS. Details: "
#define T8_BODY "The updater stopped without giving a reason. Try again later. If it " \
	"happens again, report it to AtropOS."
#define T9_BODY "Another program is installing or updating software right now. Wait until " \
	"it has finished, then try again. Details: "
#define T11_BODY "An update server sent data signed with a key this computer does not " \
	"trust. Try again later, if possible on another network. If it keeps happening, " \
	"report it to AtropOS."
#define T13_TEXT "Stopped before it finished. Nothing was changed."
#define T22_BODY "The updater could not be started. Try again later. If it happens again, " \
	"report it to AtropOS. Details: "
#define T_ID ATROPOS_BUNDLE_NAME ";pending;noarch;slowroll"

/*
 * fail_command on RUN, as Discover gets it. The text must be EXPECTED
 * exactly and the code CODE, and it is built without a line break.
 */
static gboolean
t_fail_run (const gchar *name, AtroposRun *run, PkErrorEnum code, const gchar *expected)
{
	PkErrorEnum built_code = PK_ERROR_ENUM_UNKNOWN;
	gchar *built = run_failure_text (run, &built_code);
	gboolean ok;

	test_reset ();
	fail_command (NULL, run);
	ok = strchr (built, '\n') == NULL && built_code == code && test_error_calls == 1 &&
		test_finished == 1 && test_error_code == code &&
		g_strcmp0 (test_error_text, expected) == 0;
	if (!ok)
		g_printerr ("%s: sent %s, want %s%s\n  sent: %s\n  want: %s\n", name,
			    pk_error_enum_to_string (test_error_code), pk_error_enum_to_string (code),
			    strchr (built, '\n') != NULL ? " (built with a line break)" : "",
			    test_error_text != NULL ? test_error_text : "(none)", expected);
	g_free (built);
	return ok;
}

/* The same for a command that printed OUT and ERR; UPDATE sets run->item_id. */
static gboolean
t_fail (const gchar *name, const gchar *out, const gchar *err, gint exit_code, gboolean update,
	PkErrorEnum code, const gchar *expected)
{
	AtroposRun run;
	gboolean ok;

	memset (&run, 0, sizeof run);
	run.output = g_strdup (out);
	run.stderr_text = g_strdup (err);
	run.exit_code = exit_code;
	run.item_id = update ? T_ID : NULL;
	ok = t_fail_run (name, &run, code, expected);
	atropos_run_clear (&run);
	return ok;
}

/* fail_command without a text to compare: the sent text is in test_error_text. */
static PkErrorEnum
t_send (const gchar *out, const gchar *err, gint exit_code, gboolean update)
{
	AtroposRun run;
	PkErrorEnum code = PK_ERROR_ENUM_UNKNOWN;
	gchar *built;

	memset (&run, 0, sizeof run);
	run.output = g_strdup (out);
	run.stderr_text = g_strdup (err);
	run.exit_code = exit_code;
	run.item_id = update ? T_ID : NULL;
	built = run_failure_text (&run, &code);
	if (strchr (built, '\n') != NULL)
		code = PK_ERROR_ENUM_UNKNOWN;
	g_free (built);
	test_reset ();
	fail_command (NULL, &run);
	atropos_run_clear (&run);
	return test_error_code == code ? code : PK_ERROR_ENUM_UNKNOWN;
}

/* fail_check on a check command (the refresh) that printed OUT and ERR. */
static gboolean
t_check_fail (const gchar *name, const gchar *out, const gchar *err, gint exit_code, gboolean online,
	      PkErrorEnum code, const gchar *expected)
{
	AtroposRun run;
	gboolean ok;

	memset (&run, 0, sizeof run);
	run.output = g_strdup (out);
	run.stderr_text = g_strdup (err);
	run.exit_code = exit_code;
	test_reset ();
	test_online = online;
	fail_check (NULL, NULL, &run);
	ok = test_error_calls == 1 && test_error_code == code && g_strcmp0 (test_error_text, expected) == 0;
	if (!ok)
		g_printerr ("%s: sent %s, want %s\n  sent: %s\n  want: %s\n", name,
			    pk_error_enum_to_string (test_error_code), pk_error_enum_to_string (code),
			    test_error_text != NULL ? test_error_text : "(none)", expected);
	atropos_run_clear (&run);
	test_reset ();
	return ok;
}

/* The longest " • " item of a sent text, in bytes. */
static gsize
t_longest_item (const gchar *text)
{
	const gchar *details = strstr (text, " Details: ");
	gchar **items;
	gsize longest = 0;
	guint i;

	if (details == NULL)
		return 0;
	items = g_strsplit (details + strlen (" Details: "), " \u2022 ", -1);
	for (i = 0; items[i] != NULL; i++)
		longest = MAX (longest, strlen (items[i]));
	g_strfreev (items);
	return longest;
}

/*
 * Recordings (zypper 1.14.103, libzypp 17.38.19, transactional-update
 * 6.2.1 in a container): a real zypp lock held by another zypper, seen by
 * the check's refresh, its dry run and transactional-update's zypper; and
 * transactional-update's own lock.
 */
#define S5_LOCK_ERR \
	"System management is locked by the application with pid 162 (zypper).\n" \
	"Close this application before trying again.\n"
#define S5_LOCK_XML \
	"<?xml version='1.0'?>\n" \
	"<stream>\n" \
	"<message type=\"error\">System management is locked by the application with pid 162 (zypper).\n" \
	"Close this application before trying again.</message>\n" \
	"</stream>\n"
#define S5_TU_LOCK_ERR \
	"Couldn't get lock, is another instance already running?\n"

/* Prints with ATROPOS_PK_TEST_TIMES set: the run times of the big logs. */
static void
t_time (const gchar *name, gsize bytes, gint64 ms)
{
	if (g_getenv ("ATROPOS_PK_TEST_TIMES") != NULL)
		g_print ("time: %s, %zu bytes: %lld ms\n", name, bytes, (long long) ms);
}

/*
 * Update All with OUT and ERR as transactional-update's output and exit 1,
 * through run_command and its output cap: the code and the whole text.
 */
static gboolean
t_update_big (const gchar *name, const GString *out, const gchar *err, PkErrorEnum code, const gchar *expected)
{
	gint64 started;
	gint64 took;
	gboolean ok;

	if (!runner_root () ||
	    !runner_tu ("cat \"$root/tu.out\"\ncat \"$root/tu.err\" >&2\nexit 1\n") ||
	    !test_write ("/tu.out", out->str, 0644) || !test_write ("/tu.err", err, 0644)) {
		g_printerr ("%s: no stand-in\n", name);
		return FALSE;
	}
	test_reset ();
	started = g_get_monotonic_time ();
	runner_update (0);
	took = runner_ms_since (started);
	t_time (name, out->len, took);
	ok = test_error_calls == 1 && test_finished == 1 && test_error_code == code &&
		g_strcmp0 (test_error_text, expected) == 0;
	if (!ok)
		g_printerr ("%s: sent %s, want %s\n  sent: %s\n  want: %s\n", name,
			    pk_error_enum_to_string (test_error_code), pk_error_enum_to_string (code),
			    test_error_text != NULL ? test_error_text : "(none)", expected);
	test_root_free ();
	/* runner_root () set the root's bus address; back to the guard's. */
	test_buses_reset ();
	return ok;
}

/* GetUpdates with a stand-in zypper whose refresh prints OUT and ERR and exits EXIT, while offline. */
static gboolean
t_check_offline (const gchar *name, const gchar *out, const gchar *err, gint exit_code,
		 PkErrorEnum code, const gchar *expected)
{
	gchar *code_text = g_strdup_printf ("%d", exit_code);
	gchar *calls;
	gboolean ok;

	ok = runner_root () &&
		test_standin ("/usr/bin/zypper",
			      "#!/bin/sh\nroot=${0%/usr/bin/zypper}\necho \"$*\" >> \"$root/zypper-calls\"\n"
			      "cat \"$root/zypper.out\"\ncat \"$root/zypper.err\" >&2\n"
			      "exit \"$(cat \"$root/zypper.exit\")\"\n") &&
		test_write ("/zypper.out", out, 0644) && test_write ("/zypper.err", err, 0644) &&
		test_write ("/zypper.exit", code_text, 0644);
	g_free (code_text);
	if (!ok) {
		g_printerr ("%s: no stand-in\n", name);
		return FALSE;
	}
	test_reset ();
	test_online = FALSE;
	/* The network wait: 45 short seconds. */
	atropos_test_second_us = 10 * 1000;
	pk_backend_get_updates (NULL, NULL, 0);
	atropos_test_second_us = G_USEC_PER_SEC;
	calls = runner_read ("/zypper-calls");
	ok = g_strcmp0 (calls, "--non-interactive refresh\n") == 0 && test_error_calls == 1 &&
		test_finished == 1 && test_error_code == code && g_strcmp0 (test_error_text, expected) == 0;
	if (!ok)
		g_printerr ("%s: zypper ran \"%s\", sent %s, want %s\n  sent: %s\n  want: %s\n", name,
			    calls != NULL ? calls : "", pk_error_enum_to_string (test_error_code),
			    pk_error_enum_to_string (code), test_error_text != NULL ? test_error_text : "(none)", expected);
	g_free (calls);
	test_root_free ();
	test_buses_reset ();
	test_reset ();
	return ok;
}

/*
 * Tests for the failure texts, written the same way. They compare whole
 * texts with g_strcmp0, so any change of wording shows up here.
 *
 * Fixtures marked "log" are cut from a real transactional-update.log to
 * the lines the test needs: public package names and
 * versions only. The others are built from zypper 1.14.103, libzypp
 * 17.38 and transactional-update 6.2.1 source strings.
 */
static gboolean
test_texts (void)
{
	/* Log, 2026-11-03 21:04: the kernel's %post failed in sdbootutil, zypper exit 107. */
	const gchar *script_out =
		"( 8/17) Installing: kernel-longterm-6.18.54-1.0.2.1.sr20261001.x86_64 [....done]\n"
		"( 8/17) Executing postin script for: kernel-longterm-6.18.54-1.0.2.1.sr20261001.x86_64 [.\n"
		"Couldn't find EFI system partition. It is recommended to mount it to /boot/ or /efi/.\n"
		"Alternatively, use --esp-path= to specify path to mount point.\n"
		"+ sdbootutil add-kernel 6.18.54-1.0.2.sr20261001-longterm\n"
		"warning: %post(kernel-longterm-6.18.54-1.0.2.1.sr20261001.x86_64) scriptlet failed, exit status 1\n"
		"attention]\n"
		"( 9/17) Installing: libopenh264-8-2.6.0-2.suse1699.10.x86_64 [..done]\n"
		"(17/17) Executing triggerin script for: udev-261.3-1.1.x86_64 [..done]\n"
		"Application returned with exit status 107.\n"
		"Found plugin \"/usr/lib/tukit/plugins/10-sdbootutil.tukit\"\n"
		"Discarding snapshot 2.\n"
		"transactional-update finished\n";
	const gchar *script_err =
		"ERROR: zypper --gpg-auto-import-keys --no-cd dup on /.snapshots/2/snapshot failed with exit code 107!\n"
		"Use '--interactive' for manual problem resolution.\n"
		"Removing snapshot #2...\n";
	/* Log, 2026-11-04 02:57: five NVIDIA libraries no dup repository offers. */
	const gchar *orphan_out =
		"Warning: You are about to do a distribution upgrade with all enabled repositories. "
		"Make sure these repositories are compatible before you continue. See 'man zypper' "
		"for more information about this command.\n"
		"Computing distribution upgrade...\n"
		"5 Problems:\n"
		"Problem: 1: problem with the installed libOpenCL1-2.3.4-71.1.x86_64\n"
		"Problem: 2: problem with the installed libnvidia-egl-gbm1-1.1.3-14.1.x86_64\n"
		"Problem: 3: problem with the installed libnvidia-egl-wayland1-1.1.22-60.1.x86_64\n"
		"Problem: 4: problem with the installed libnvidia-egl-x111-1.0.6-28.3.x86_64\n"
		"Problem: 5: problem with the installed nvidia-libXNVCtrl-595.112.07-2.1.x86_64\n"
		"\n"
		"Problem: 1: Detailed information:\n"
		"- problem with the installed libOpenCL1-2.3.4-71.1.x86_64\n"
		"- the installed libOpenCL1-2.3.4-71.1.x86_64 does not belong to a distupgrade repository and must be replaced\n"
		"Solution 1: install libOpenCL1-2.3.4-3.1.x86_64 from vendor openSUSE\n"
		"replacing libOpenCL1-2.3.4-71.1.x86_64 from vendor obs://build.suse.de/Proprietary:X11:Drivers\n"
		"Solution 2: keep obsolete libOpenCL1-2.3.4-71.1.x86_64\n"
		"\n"
		"Choose from above solutions by number or skip, retry or cancel [1/2/s/r/c/d/?] (c): c\n"
		"Application returned with exit status 4.\n"
		"Removing snapshot #4...\n"
		"Discarding snapshot 4.\n"
		"transactional-update finished\n";
	/* Log, 2026-12-09 22:10: a file conflict on /usr/share/pixmaps, on stderr. */
	const gchar *conflict_out =
		"Retrieving: kdeplasma6-addons-lang-6.8.3-1.2.noarch (repo-oss) (822/823), 800.6 KiB\n"
		"Verifying [............................done]\n"
		"(  0/824) Executing pretrans script for: kernel-firmware-qcom-20261114-1.1.noarch [..done]\n"
		"(  0/824) Executing pretrans script for: kernel-firmware-nvidia-20261014-1.1.noarch [..done]\n"
		"Preparing [....done]\n"
		"Application returned with exit status 8.\n"
		"tukit 6.1.3 started\n"
		"Options: --log=console --discard abort 25\n"
		"Discarding snapshot 25.\n"
		"Transaction completed.\n"
		"transactional-update finished\n";
	const gchar *conflict_err =
		"Problem occurred during or after installation or removal of packages:\n"
		"Executing the transaction failed because of the following problems:\n"
		"    file /usr/share/pixmaps from install of distribution-logos-AtropOS-20261020-8.1.noarch "
		"conflicts with file from package filesystem-84.87-21.2.x86_64\n"
		"\n"
		"\n"
		"Please see the above error message for a hint.\n"
		"ERROR: zypper --gpg-auto-import-keys --no-cd dup on /.snapshots/25/snapshot failed with exit code 8!\n"
		"Use '--interactive' for manual problem resolution.\n"
		"Removing snapshot #25...\n";
	const gchar *conflict_text = T_U T3_BODY " Details: /usr/share/pixmaps is in both "
		"distribution-logos-AtropOS-20261020-8.1.noarch and filesystem-84.87-21.2.x86_64.";
	/* Log, 2026-12-09 22:37 (P1): zypper's "(404/823)" counter is not an HTTP 404. */
	const gchar *counter_out =
		"In cache libQt6QuickDialogs2Utils6-6.12.1-1.1.x86_64.rpm (404/823),  27.8 KiB\n"
		"Verifying [............................done]\n"
		"Preparing [....done]\n"
		"Application returned with exit status 8.\n";
	/* zypp's disk check (librpm: "needs %lu%cB more space on the %s filesystem"). */
	const gchar *disk_err =
		"Problem occurred during or after installation or removal of packages:\n"
		"Executing the transaction failed because of the following problems:\n"
		"    installing package kernel-firmware-nvidia-20261114-1.1.noarch needs 245MB more space on the / filesystem\n"
		"\n"
		"Please see the above error message for a hint.\n"
		"ERROR: zypper --gpg-auto-import-keys --no-cd dup on /.snapshots/25/snapshot failed with exit code 8!\n";
	/*
	 * A recorded run (zypper 1.14.103, a test
	 * repository re-signed with a key the system does not have), cut to
	 * the lines needed; its local URL is replaced. zypper refresh without
	 * --gpg-auto-import-keys: stdout, stderr, exit 4.
	 */
	const gchar *key_out =
		"Retrieving repository 'keytest' metadata [..\n"
		"Looking for gpg keys in repository keytest.\n"
		"  gpgkey=http://download.example.org/repo/repodata/repomd.xml.key\n"
		"..\n"
		"\n"
		"New repository or package signing key received:\n"
		"\n"
		"  Repository:       keytest\n"
		"  Key Fingerprint:  E29B 3A42 5785 3CD4 32CD 0B7C 6A5F E1A9 0A66 CCF7\n"
		"  Key Name:         AtropOS key test k2 <k2@test.invalid>\n"
		"  Key Algorithm:    RSA 2048\n"
		"  Rpm Name:         gpg-pubkey-0a66ccf7-6b2c31b8\n"
		"\n"
		"    Note: Signing data enables the recipient to verify that no modifications occurred after the data\n"
		"    were signed. Accepting data with no, wrong or unknown signature can lead to a corrupted system\n"
		"    and in extreme cases even to a system compromise.\n"
		"\n"
		"Do you want to reject the key, trust temporarily, or trust always? [r/t/a/?] (r): r\n"
		"error]\n";
	const gchar *key_err =
		"Repository 'keytest' is invalid.\n"
		"[keytest|http://download.example.org/repo] Failed to retrieve new repository metadata.\n"
		"History:\n"
		" - Signature verification failed for repomd.xml\n"
		"Please check if the URIs defined for this repository are pointing to a valid repository.\n"
		"Skipping repository 'keytest' because of the above error.\n"
		"Could not refresh the repositories because of errors.\n";
	/* The same, the check's dry run (zypper --xmlout ... dup --dry-run), exit 4, no stderr. */
	const gchar *key_xml =
		"<?xml version='1.0'?>\n"
		"<stream>\n"
		"<progress id=\"raw-refresh\" name=\"Retrieving repository &apos;keytest&apos; metadata\" value=\"0\"/>\n"
		"<message type=\"info\">Looking for gpg keys in repository keytest.</message>\n"
		"<message type=\"info\">\n"
		"New repository or package signing key received:\n"
		"\n"
		"&lt;gpgkey-info&gt;&lt;repository&gt;keytest&lt;/repository&gt;&lt;key-name&gt;AtropOS key "
		"test k2 &amp;lt;k2@test.invalid&amp;gt;&lt;/key-name&gt;&lt;rpm-name&gt;"
		"gpg-pubkey-3a783d4e-6b2c31bd&lt;/rpm-name&gt;&lt;/gpgkey-info&gt;\n"
		"</message>\n"
		"<prompt id=\"14\">\n"
		"<text>Do you want to reject the key, trust temporarily, or trust always?</text>\n"
		"<option default=\"1\" value=\"r\" desc=\"Don&apos;t trust the key.\"/>\n"
		"<option value=\"t\" desc=\"Trust the key temporarily.\"/>\n"
		"</prompt>\n"
		"<progress id=\"raw-refresh\" name=\"Retrieving repository &apos;keytest&apos; metadata\" done=\"0\"/>\n"
		"<message type=\"error\">Repository &apos;keytest&apos; is invalid.\n"
		"[keytest|http://download.example.org/repo] Failed to retrieve new repository metadata.\n"
		"History:\n"
		" - Signature verification failed for repomd.xml\n"
		"Please check if the URIs defined for this repository are pointing to a valid repository.\n"
		"</message>\n"
		"<message type=\"warning\">Skipping repository &apos;keytest&apos; because of the above error.</message>\n"
		"<message type=\"error\">Some of the repositories have not been refreshed because of an error.</message>\n"
		"</stream>\n";
	/* "Signature verification failed for file ... from repository ..." is T23 (test_fixes). */
	const gchar *const key_lines[] = {
		"New repository or package signing key received:\n",
		"File 'repomd.xml' from repository 'Example' is signed with an unknown key '9ABCDEF012345678'.\n",
		"foo-1-1.1.x86_64.rpm: Signatures public key is not available\n",
		NULL,
	};
	gchar *text;
	GString *log;
	guint i;

	/* F25 F34: the update's setup-script failure, and exit 107 alone. */
	if (!t_fail ("11-03 setup script", script_out, script_err, 1, TRUE,
		     PK_ERROR_ENUM_PACKAGE_FAILED_TO_CONFIGURE,
		     T_U T4_BODY " Details: setup failed for kernel-longterm-6.18.54-1.0.2.1.sr20261001.x86_64.") ||
	    !t_fail ("exit 107 without a scriptlet line", "Application returned with exit status 107.\n",
		     "ERROR: zypper dup on /.snapshots/2/snapshot failed with exit code 107!\n", 1, TRUE,
		     PK_ERROR_ENUM_PACKAGE_FAILED_TO_CONFIGURE, T_U T4_BODY) ||
	    !t_fail ("four setup scripts", "warning: %post(a-1-1.x86_64) scriptlet failed, exit status 1\n"
		     "warning: %post(b-1-1.x86_64) scriptlet failed, exit status 1\n"
		     "warning: %post(c-1-1.x86_64) scriptlet failed, exit status 1\n"
		     "warning: %post(d-1-1.x86_64) scriptlet failed, exit status 1\n", "", 107, FALSE,
		     PK_ERROR_ENUM_PACKAGE_FAILED_TO_CONFIGURE,
		     T_C T4_BODY " Details: setup failed for a-1-1.x86_64, b-1-1.x86_64, c-1-1.x86_64 "
		     "and 1 more package."))
		return FALSE;
	/* F33: an earlier "exit status 0" is skipped; zypper's code wins over a scriptlet's. */
	if (t_exit ("Application returned with exit status 0.\nApplication returned with exit status 8.\n", 1) != 8 ||
	    t_exit ("warning: %post(x-1-1.x86_64) scriptlet failed, exit status 3\n"
		    "ERROR: zypper dup on /.snapshots/2/snapshot failed with exit code 107!\n", 4) != 107 ||
	    t_exit ("Application returned with exit status 0.\n", 4) != 4) {
		g_printerr ("embedded exit code failed\n");
		return FALSE;
	}
	/* F28 F34: the vendor/orphan problems keep their cause, without zypper's "1: ". */
	if (!t_fail ("11-04 02:57 orphans", orphan_out, "", 1, TRUE, PK_ERROR_ENUM_DEP_RESOLUTION_FAILED,
		     T_U T6_ORPHAN
		     "libOpenCL1 is installed, but no update server offers it any more \u2022 "
		     "libnvidia-egl-gbm1 is installed, but no update server offers it any more \u2022 "
		     "libnvidia-egl-wayland1 is installed, but no update server offers it any more \u2022 "
		     "libnvidia-egl-x111 is installed, but no update server offers it any more \u2022 "
		     "nvidia-libXNVCtrl is installed, but no update server offers it any more"))
		return FALSE;
	/* F34: stdout and stderr both reach the text; the reason is on stderr. */
	if (!t_fail ("12-09 22:10 file conflict", conflict_out, conflict_err, 1, TRUE,
		     PK_ERROR_ENUM_PACKAGE_CONFLICTS, conflict_text) ||
	    !t_fail ("P1 (404/823) is a counter", counter_out, conflict_err, 1, TRUE,
		     PK_ERROR_ENUM_PACKAGE_CONFLICTS, conflict_text) ||
	    !t_fail ("package lock is not a lock", "The following item is locked and will not be changed by any action:\n"
		     " Available:\n  firefox\n", conflict_err, 1, TRUE, PK_ERROR_ENUM_PACKAGE_CONFLICTS,
		     conflict_text))
		return FALSE;
	/* F26: P10, a version with 404 in it, and the HTTP forms that are a 404. */
	if (!t_fail ("P10 version 20260404", "In cache kernel-firmware-intel-20260404-1.1.noarch.rpm (3/9),   1.2 MiB\n"
		     "warning: %post(grub2-2.12-1.1.x86_64) scriptlet failed, exit status 1\n",
		     "ERROR: zypper --gpg-auto-import-keys --no-cd dup on /.snapshots/9/snapshot failed with exit code 107!\n",
		     1, TRUE, PK_ERROR_ENUM_PACKAGE_FAILED_TO_CONFIGURE,
		     T_U T4_BODY " Details: setup failed for grub2-2.12-1.1.x86_64.") ||
	    zypper_error_code (4, "Retrieving: foo-1-1.x86_64.rpm [404 Not Found]\n") != PK_ERROR_ENUM_PACKAGE_DOWNLOAD_FAILED ||
	    zypper_error_code (4, "File './x86_64/foo-1-1.x86_64.rpm' not found on medium 'http://x/'\n") !=
	    PK_ERROR_ENUM_PACKAGE_DOWNLOAD_FAILED) {
		g_printerr ("hard 404 forms failed\n");
		return FALSE;
	}
	/* T1: at most three file names, then "and N more". */
	log = g_string_new (NULL);
	for (i = 1; i <= 5; i++)
		g_string_append_printf (log, "Preloading: p%u-1-1.x86_64.rpm [The requested URL returned error: 404]\n", i);
	if (!t_fail ("five missing files", log->str, "", 1, TRUE, PK_ERROR_ENUM_PACKAGE_DOWNLOAD_FAILED,
		     T_U T1_BODY "not on the server yet: p1-1-1.x86_64.rpm, p2-1-1.x86_64.rpm, "
		     "p3-1-1.x86_64.rpm and 2 more."))
		return FALSE;
	g_string_free (log, TRUE);
	/* T5: rpm's disk check and a plain ENOSPC. */
	if (!t_fail ("rpm needs more space", conflict_out, disk_err, 1, TRUE, PK_ERROR_ENUM_NO_SPACE_ON_DEVICE,
		     T_U T5_BODY) ||
	    !t_fail ("no space left", "", "error: unpacking of archive failed: cpio: write failed - No space left on device\n",
		     8, FALSE, PK_ERROR_ENUM_NO_SPACE_ON_DEVICE, T_C T5_BODY))
		return FALSE;
	/* F28: twelve problems are five items and "and 7 more". */
	log = g_string_new ("Computing distribution upgrade...\n12 Problems:\n");
	for (i = 1; i <= 12; i++)
		g_string_append_printf (log, "Problem: %u: nothing provides 'libnvidia-egl-wayland%u = 1.1.22' "
					"needed by the to be installed nvidia-gl-G07-620.85.02-1.1.x86_64\n", i, i);
	if (!t_fail ("twelve problems", log->str,
		     "ERROR: zypper --gpg-auto-import-keys --no-cd dup on /.snapshots/9/snapshot failed with exit code 4!\n",
		     1, TRUE, PK_ERROR_ENUM_DEP_RESOLUTION_FAILED,
		     T_U T6_BODY
		     "nvidia-gl-G07 needs libnvidia-egl-wayland1 = 1.1.22, which no update server provides \u2022 "
		     "nvidia-gl-G07 needs libnvidia-egl-wayland2 = 1.1.22, which no update server provides \u2022 "
		     "nvidia-gl-G07 needs libnvidia-egl-wayland3 = 1.1.22, which no update server provides \u2022 "
		     "nvidia-gl-G07 needs libnvidia-egl-wayland4 = 1.1.22, which no update server provides \u2022 "
		     "nvidia-gl-G07 needs libnvidia-egl-wayland5 = 1.1.22, which no update server provides \u2022 "
		     "and 7 more"))
		return FALSE;
	g_string_free (log, TRUE);
	/* F28: fourteen packages that need one capability are one item. */
	{
		const gchar *const libs[] = {
			"libQt6Core6", "libQt6Gui6", "libQt6Widgets6", "libQt6Network6", "libQt6DBus6",
			"libQt6Qml6", "libQt6Quick6", "libQt6Svg6", "libQt6Sql6", "libQt6Xml6",
			"libQt6Test6", "libQt6OpenGL6", "libQt6PrintSupport6", "libQt6Concurrent6", NULL,
		};

		log = g_string_new ("14 Problems:\n");
		for (i = 0; libs[i] != NULL; i++)
			g_string_append_printf (log, "Problem: %u: nothing provides 'libQt6Core.so.6(Qt_6.13)(64bit)' "
						"needed by the to be installed %s-6.13.0-1.1.x86_64\n", i + 1, libs[i]);
		if (!t_fail ("one capability", log->str, "", 4, FALSE, PK_ERROR_ENUM_DEP_RESOLUTION_FAILED,
			     T_C T6_BODY "14 packages need libQt6Core.so.6(Qt_6.13)(64bit), which no update "
			     "server provides: libQt6Core6, libQt6Gui6, libQt6Widgets6 and 11 more"))
			return FALSE;
		g_string_free (log, TRUE);
	}
	/* F28: every row kind, version relations in words, a detail repeated once. */
	if (!t_fail ("dependency rows", "Problem: 1: conflicting requests\n"
		     "Problem: 2: nothing provides 'bar < 2' needed by the to be installed baz-1-1.x86_64\n"
		     "Problem: 3: the installed qux-3-1.noarch requires 'quux >= 3', but this requirement cannot be provided\n"
		     "Problem: 4: problem with the installed old-1-1.x86_64\n"
		     "Problem: 5: the to be installed a-1-1.x86_64 conflicts with 'b <= 2' provided by the installed b-2-1.x86_64\n"
		     "Problem: 2: Detailed information:\n"
		     "- nothing provides 'bar < 2' needed by the to be installed baz-1-1.x86_64\n"
		     "not installable providers: quux-2-1.noarch[repo-oss]\n", "", 4, FALSE,
		     PK_ERROR_ENUM_DEP_RESOLUTION_FAILED,
		     T_C T6_BODY "the requested packages conflict with each other \u2022 "
		     "baz needs bar older than 2, which no update server provides \u2022 "
		     "qux needs quux at least 3, which is not available \u2022 problem with old \u2022 "
		     "a-1-1.x86_64 conflicts with 'b up to 2' provided by b-2-1.x86_64") ||
	    zypper_error_code (4, "- nothing provides 'x' needed by the to be installed y-1-1.x86_64\n") !=
	    PK_ERROR_ENUM_DEP_RESOLUTION_FAILED) {
		g_printerr ("dependency rows failed\n");
		return FALSE;
	}
	/* F25 F35: the licence log of 2026-11-05 (main ()), and each of its two lines alone. */
	if (!t_fail ("licence line 1", "Aborting installation due to the need for license confirmation.\n", "", 1, TRUE,
		     PK_ERROR_ENUM_PACKAGE_INSTALL_BLOCKED, T_U T2_BODY) ||
	    !t_fail ("licence line 2", "Please restart the operation in interactive mode and confirm your agreement "
		     "with required licenses, or use the --auto-agree-with-licenses option.\n", "", 4, FALSE,
		     PK_ERROR_ENUM_NO_LICENSE_AGREEMENT, T_C T2_BODY) ||
	    /* The licence's own words can look like a solver problem. */
	    !t_fail ("licence text says unresolved", "In order to install 'nvidia-gl-G07' (from repository "
		     "'NVIDIA'), you must agree to the terms of the following license agreement:\n"
		     "Any dispute that remains unresolved shall be settled by the courts of California.\n"
		     "Aborting installation due to the need for license confirmation.\n", "", 1, TRUE,
		     PK_ERROR_ENUM_PACKAGE_INSTALL_BLOCKED, T_U T2_BODY))
		return FALSE;
	/* F27 P11: a repeated final line keeps its last place and is shown. */
	log = g_string_new ("Couldn't find EFI system partition. It is recommended to mount it to /boot/ or /efi/.\n");
	for (i = 1; i <= 20; i++)
		g_string_append_printf (log, "( %u/20) Installing: pkg%u-1-1.1.x86_64 [..done]\n", i, i);
	g_string_append (log, "+ sdbootutil add-kernel 6.18.54-1-longterm\n"
			 "Alternatively, use --esp-path= to specify path to mount point.\n"
			 "sdbootutil: could not install the kernel\n"
			 "dracut: Executing: /usr/bin/dracut --force\n"
			 "Couldn't find EFI system partition. It is recommended to mount it to /boot/ or /efi/.\n"
			 "kernel-install: exit 1\n"
			 "Couldn't find EFI system partition. It is recommended to mount it to /boot/ or /efi/.\n"
			 "Application returned with exit status 1.\n");
	if (!t_fail ("P11 last copy", log->str, "Removing snapshot #9...\n", 1, TRUE, PK_ERROR_ENUM_INTERNAL_ERROR,
		     T_U T7_BODY "Alternatively, use --esp-path= to specify path to mount point. \u2022 "
		     "sdbootutil: could not install the kernel \u2022 dracut: Executing: /usr/bin/dracut --force \u2022 "
		     "kernel-install: exit 1 \u2022 Couldn't find EFI system partition. It is recommended to "
		     "mount it to /boot/ or /efi/."))
		return FALSE;
	g_string_free (log, TRUE);
	/* F27 P12: one very long row is cut to 300 bytes; the reason after it stays. */
	{
		GString *list = g_string_new (NULL);
		gchar *cut;
		gchar *expected;

		for (i = 0; i < 823; i++)
			g_string_append_printf (list, "pkg%u ", i);
		g_strchomp (list->str);
		/* No summary head above it: a summary list is not shown at all. */
		log = g_string_new (NULL);
		g_string_append_printf (log, "%s\n", list->str);
		g_string_append (log, "Backend:  single_rpmtrans\n"
				 "Continue? [y/n/v/...? shows all options] (y): y\n"
				 "Error: RPM failed: foo-1.0-1.1.x86_64 could not be installed.\n");
		cut = g_strndup (list->str, ATROPOS_ITEM_MAX - 3);
		expected = g_strconcat (T_U T7_BODY,
					cut, "\u2026 \u2022 Error: RPM failed: foo-1.0-1.1.x86_64 could not be installed. \u2022 "
					"ERROR: zypper --gpg-auto-import-keys --no-cd dup on /.snapshots/9/snapshot "
					"failed with exit code 8!", NULL);
		if (!t_fail ("P12 long row", log->str,
			     "ERROR: zypper --gpg-auto-import-keys --no-cd dup on /.snapshots/9/snapshot failed with exit code 8!\n"
			     "Use '--interactive' for manual problem resolution.\nRemoving snapshot #9...\n",
			     1, TRUE, PK_ERROR_ENUM_TRANSACTION_ERROR, expected) ||
		    t_longest_item (test_error_text) > ATROPOS_ITEM_MAX) {
			g_printerr ("P12: longest item %zu bytes\n", t_longest_item (test_error_text));
			return FALSE;
		}
		g_free (expected);
		g_free (cut);
		g_string_free (log, TRUE);
		g_string_free (list, TRUE);
	}
	/* F23 F27: six long lines: as many as fit in the cap, the final one included, no "…". */
	{
		GString *last = g_string_new ("reason 6: ");

		for (i = 0; i < 28; i++)
			g_string_append (last, "0123456789");
		log = g_string_new (NULL);
		for (i = 1; i <= 6; i++)
			g_string_append_printf (log, "reason %u: %s\n", i, last->str + strlen ("reason 6: "));
		if (t_send (log->str, "", 1, FALSE) != PK_ERROR_ENUM_INTERNAL_ERROR ||
		    strlen (test_error_text) > ATROPOS_TEXT_MAX || strstr (test_error_text, "\u2026") != NULL ||
		    !g_str_has_suffix (test_error_text, last->str) ||
		    strstr (test_error_text, "reason 2:") != NULL || strstr (test_error_text, "reason 3:") == NULL) {
			g_printerr ("six long lines: %zu bytes: %s\n", strlen (test_error_text), test_error_text);
			return FALSE;
		}
		g_string_free (log, TRUE);
		g_string_free (last, TRUE);
	}
	/* compose: six long file conflicts stop before the cap and count the rest. */
	log = g_string_new (NULL);
	for (i = 1; i <= 6; i++) {
		g_string_append_printf (log, "file /usr/share/%u/", i);
		for (guint k = 0; k < 20; k++)
			g_string_append (log, "abcdefghij");
		g_string_append (log, " from install of a-1-1.noarch conflicts with file from package b-1-1.noarch\n");
	}
	if (t_send ("", log->str, 8, FALSE) != PK_ERROR_ENUM_PACKAGE_CONFLICTS ||
	    strlen (test_error_text) > ATROPOS_TEXT_MAX || strstr (test_error_text, "\u2026") != NULL ||
	    !g_str_has_suffix (test_error_text, " more files.") ||
	    strstr (test_error_text, "/usr/share/1/") == NULL) {
		g_printerr ("six long conflicts: %zu bytes: %s\n", strlen (test_error_text), test_error_text);
		return FALSE;
	}
	g_string_free (log, TRUE);
	/* F31: zypper's and transactional-update's progress lines are noise. */
	if (!t_fail ("noise lines", "SELinux: Relabeled /var/lib/selinux from unconfined_u:object_r:var_lib_t:s0 "
		     "to unconfined_u:object_r:semanage_store_t:s0\n"
		     "Separate /var detected.\n"
		     "Backend:  single_rpmtrans\n"
		     "Continue? [y/n/v/...? shows all options] (y): y\n"
		     "Preloading Packages [..\n"
		     "(  1/4) Installing: glibc-2.44-4.1.x86_64 [..done]\n"
		     "(  1/4) Executing postin script for: glibc-2.44-4.1.x86_64 [.\n"
		     ".......\n"
		     ".done]\n"
		     "attention]\n"
		     "Verifying [....done]\n"
		     "diff: /etc/products.d: No such file or directory\n"
		     "diff: /.snapshots/28/snapshot/etc/products.d: No such file or directory\n"
		     "Package download size:   2.1 GiB\n"
		     "Package install size change:\n"
		     "|     933.2 KiB  required by packages that will be installed\n"
		     "933.2 KiB  |  -      0 B    released by packages that will be removed\n"
		     "Warning: The following files were changed in the snapshot, but are shadowed by\n"
		     "other mounts and will not be visible to the system:\n"
		     "/.snapshots/28/snapshot/boot/initrd\n"
		     "Unblock or discard? [5831/...? shows all options] (discard): discard\n"
		     "Abort, retry, ignore? [a/r/i] (a): a\n"
		     "ERROR: Snapshot 28 could not be closed: sdbootutil failed\n", "", 1, TRUE,
		     PK_ERROR_ENUM_INTERNAL_ERROR,
		     T_U T7_BODY "ERROR: Snapshot 28 could not be closed: sdbootutil failed"))
		return FALSE;
	/* F29 F30: a short unknown failure gets the head too; nothing is passed through raw. */
	if (!t_fail ("short failure", "mirror down\n", "", 4, FALSE, PK_ERROR_ENUM_TRANSACTION_ERROR,
		     T_C T7_BODY "mirror down") ||
	    !t_fail ("markup in a line", "", "requires 'bar < 2' and <b>x</b>\n", 4, FALSE,
		     PK_ERROR_ENUM_TRANSACTION_ERROR, T_C T7_BODY "requires 'bar \u2039 2' and \u2039b>x\u2039/b>"))
		return FALSE;
	/* T8 T10: only noise; no output at all. */
	if (!t_fail ("only noise", "In cache foo.rpm (1/1), 1 KiB\nApplication returned with exit status 0.\n"
		     "Application returned with exit status 8.\nDiscarding snapshot 3.\n", "", 1, TRUE,
		     PK_ERROR_ENUM_TRANSACTION_ERROR, T_U T8_BODY " Details: error code 8.") ||
	    !t_fail ("no output", "", "", 4, FALSE, PK_ERROR_ENUM_TRANSACTION_ERROR,
		     "The updater stopped with no output (code 4). Nothing was changed. Try again later. "
		     "If it happens again, report it to AtropOS."))
		return FALSE;
	/* F29 T9: transactional-update's lock and zypp's lock (zypper exit 7). */
	if (!t_fail ("P2 t-u lock", "", "Couldn't get lock, is another instance already running?\n", 1, TRUE,
		     PK_ERROR_ENUM_CANNOT_GET_LOCK,
		     T_U T9_BODY "Couldn't get lock, is another instance already running?") ||
	    !t_fail ("P4 zypp lock", "", "System management is locked by the application with pid 4242 (zypper).\n"
		     "Close this application before trying again.\n", 7, FALSE, PK_ERROR_ENUM_CANNOT_GET_LOCK,
		     T_C T9_BODY "System management is locked by the application with pid 4242 (zypper).") ||
	    !t_fail ("zypper exit 7 in t-u", "", "ERROR: zypper dup on /.snapshots/9/snapshot failed with exit code 7!\n",
		     1, TRUE, PK_ERROR_ENUM_CANNOT_GET_LOCK,
		     T_U T9_BODY "ERROR: zypper dup on /.snapshots/9/snapshot failed with exit code 7!"))
		return FALSE;
	/* F29 T22 T13: the updater did not start; Cancel. */
	{
		AtroposRun run;

		memset (&run, 0, sizeof run);
		run.exit_code = -1;
		run.item_id = T_ID;
		run.error = g_strdup ("Failed to execute child process \u201c/usr/sbin/transactional-update\u201d "
				      "(No such file or directory)");
		if (!t_fail_run ("P3 spawn", &run, PK_ERROR_ENUM_FAILED_INITIALIZATION,
				 T_U T22_BODY "Failed to execute child process \u201c/usr/sbin/transactional-update\u201d "
				 "(No such file or directory)"))
			return FALSE;
		atropos_run_clear (&run);
		memset (&run, 0, sizeof run);
		run.exit_code = 143;
		run.cancelled = TRUE;
		run.item_id = T_ID;
		run.output = g_strdup ("Retrieving: a-1-1.x86_64 (repo-oss) (1/4), 1 KiB\n");
		if (!t_fail_run ("cancelled", &run, PK_ERROR_ENUM_TRANSACTION_CANCELLED, T13_TEXT))
			return FALSE;
		atropos_run_clear (&run);
	}
	/* F25: codes Discover drops during Update All; a check keeps them. 137 is a kill. */
	if (!t_fail ("exit 5 update", "", "Root privileges are required to run this command.\n", 5, TRUE,
		     PK_ERROR_ENUM_TRANSACTION_ERROR, T_U T7_BODY "Root privileges are required to run this command.") ||
	    !t_fail ("exit 5 check", "", "Root privileges are required to run this command.\n", 5, FALSE,
		     PK_ERROR_ENUM_NOT_AUTHORIZED, T_C T7_BODY "Root privileges are required to run this command.") ||
	    !t_fail ("exit 105 update", "", "", 105, TRUE, PK_ERROR_ENUM_TRANSACTION_ERROR,
		     "The updater stopped with no output (code 105). Nothing was changed. Try again later. "
		     "If it happens again, report it to AtropOS.") ||
	    zypper_error_code (105, NULL) != PK_ERROR_ENUM_TRANSACTION_CANCELLED ||
	    zypper_error_code (137, NULL) != PK_ERROR_ENUM_PROCESS_KILL ||
	    zypper_error_code (1, "Application returned with exit status 137.\n") != PK_ERROR_ENUM_PROCESS_KILL) {
		g_printerr ("update and check codes failed\n");
		return FALSE;
	}
	/* F36 T11: an untrusted key, in the check's refresh, its dry run and the update. */
	if (!t_check_fail ("refresh key", key_out, key_err, 4, TRUE, PK_ERROR_ENUM_GPG_FAILURE, T_C T11_BODY) ||
	    !t_check_fail ("dry-run key", key_xml, "", 4, TRUE, PK_ERROR_ENUM_GPG_FAILURE, T_C T11_BODY) ||
	    !t_fail ("update key", key_out, "Repository 'keytest' is invalid.\n"
		     " - Signature verification failed for repomd.xml\n"
		     "Some of the repositories have not been refreshed because of an error.\n"
		     "ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 4!\n", 1, TRUE,
		     PK_ERROR_ENUM_GPG_FAILURE, T_U T11_BODY) ||
	    zypper_error_code (4, "Accepting file 'repomd.xml' signed with an unknown key '9ABCDEF012345678'.\n") ==
	    PK_ERROR_ENUM_GPG_FAILURE) {
		g_printerr ("untrusted key failed\n");
		return FALSE;
	}
	for (i = 0; key_lines[i] != NULL; i++) {
		text = g_strdup_printf ("key line %u", i);
		if (!t_fail (text, key_lines[i], "", 4, FALSE, PK_ERROR_ENUM_GPG_FAILURE, T_C T11_BODY)) {
			g_free (text);
			return FALSE;
		}
		g_free (text);
	}
	/* T12: the check's own texts, in one paragraph. */
	{
		const gchar *unreachable =
			"Retrieving repository 'repo-oss' metadata [error]\n"
			"Download (curl) error for 'http://download.opensuse.org/slowroll/repo/oss/repodata/repomd.xml':\n"
			"Error code: Connection failed\n"
			"Error message: Could not resolve host: download.opensuse.org\n";
		AtroposLog *parsed = log_parse (unreachable);
		gchar *built = unreachable_text (parsed);

		if (strchr (built, '\n') != NULL ||
		    !t_check_fail ("unreachable", "", unreachable, 4, TRUE, PK_ERROR_ENUM_REPO_NOT_AVAILABLE,
				   "Could not check for updates because the update servers could not be "
				   "reached. This is usually temporary. Try again in a few minutes. Details: "
				   "Error message: Could not resolve host: download.opensuse.org") ||
		    !t_check_fail ("offline", "", unreachable, 4, FALSE, PK_ERROR_ENUM_NO_NETWORK,
				   "Could not check for updates because this computer is not connected to "
				   "the internet. Connect to a network and check again.") ||
		    !t_check_fail ("check licence through fail_check", "Aborting installation due to the need "
				   "for license confirmation.\n", "", 4, TRUE, PK_ERROR_ENUM_NO_LICENSE_AGREEMENT,
				   T_C T2_BODY)) {
			g_printerr ("check texts failed: %s\n", built);
			return FALSE;
		}
		g_free (built);
		log_free (parsed);
	}
	/* Real lock recordings give T9, the check's refresh also while offline. */
	if (!t_check_fail ("recorded lock, refresh", "", S5_LOCK_ERR, 7, TRUE, PK_ERROR_ENUM_CANNOT_GET_LOCK,
			   T_C T9_BODY "System management is locked by the application with pid 162 (zypper).") ||
	    !t_check_fail ("recorded lock, refresh offline", "", S5_LOCK_ERR, 7, FALSE, PK_ERROR_ENUM_CANNOT_GET_LOCK,
			   T_C T9_BODY "System management is locked by the application with pid 162 (zypper).") ||
	    !t_fail ("recorded lock, dry run", S5_LOCK_XML, "", 7, FALSE, PK_ERROR_ENUM_CANNOT_GET_LOCK,
		     T_C T9_BODY "System management is locked by the application with pid 162 (zypper).") ||
	    !t_fail ("recorded lock, transactional-update's zypper", "", S5_LOCK_ERR, 7, TRUE, PK_ERROR_ENUM_CANNOT_GET_LOCK,
		     T_U T9_BODY "System management is locked by the application with pid 162 (zypper).") ||
	    /* as transactional-update passes it on: its own exit 1 and its ERROR line (6.2.1's wording) */
	    !t_fail ("recorded lock, through transactional-update", "", S5_LOCK_ERR
		     "ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 7!\n", 1, TRUE,
		     PK_ERROR_ENUM_CANNOT_GET_LOCK,
		     T_U T9_BODY "System management is locked by the application with pid 162 (zypper).") ||
	    !t_fail ("recorded transactional-update lock", "", S5_TU_LOCK_ERR, 1, TRUE, PK_ERROR_ENUM_CANNOT_GET_LOCK,
		     T_U T9_BODY "Couldn't get lock, is another instance already running?"))
		return FALSE;
	/*
	 * While the network monitor says offline, a reason in the log comes
	 * before "not connected" (seen in an end-to-end run); a failure
	 * without one still says "not connected".
	 */
	{
		const gchar *unreachable_err =
			"Retrieving repository 'repo-oss' metadata [error]\n"
			"Download (curl) error for 'http://download.opensuse.org/slowroll/repo/oss/repodata/repomd.xml':\n"
			"Error code: Connection failed\n"
			"Error message: Could not resolve host: download.opensuse.org\n";

		if (!t_check_offline ("offline, untrusted key", key_out, key_err, 4, PK_ERROR_ENUM_GPG_FAILURE,
				      T_C T11_BODY) ||
		    !t_check_offline ("offline, zypp lock", "", S5_LOCK_ERR, 7, PK_ERROR_ENUM_CANNOT_GET_LOCK,
				      T_C T9_BODY "System management is locked by the application with pid 162 (zypper).") ||
		    !t_check_offline ("offline, unreachable", "", unreachable_err, 4, PK_ERROR_ENUM_NO_NETWORK,
				      "Could not check for updates because this computer is not connected to "
				      "the internet. Connect to a network and check again."))
			return FALSE;
	}
	/*
	 * Big logs through run_command's cap. The reason at the end of
	 * 12 MB, a licence line at the start of a cut log, and 3.6 MB of
	 * file conflicts (20,000 rows, which took about 1 s before the cap).
	 */
	{
		const gchar *conflict_end =
			"Problem occurred during or after installation or removal of packages:\n"
			"Executing the transaction failed because of the following problems:\n"
			"    file /usr/share/pixmaps from install of distribution-logos-AtropOS-20261020-8.1.noarch "
			"conflicts with file from package filesystem-84.87-21.2.x86_64\n"
			"\n"
			"Please see the above error message for a hint.\n"
			"Application returned with exit status 8.\n";
		const gchar *tu_err =
			"ERROR: zypper --gpg-auto-import-keys --no-cd dup on /.snapshots/25/snapshot failed with exit code 8!\n"
			"Use '--interactive' for manual problem resolution.\n"
			"Removing snapshot #25...\n";
		GString *big = g_string_new (RUNNER_REPLAY_621_OUT_1);
		gboolean ok;

		/* The 6.2.1 replay up to zypper, 12 MB of installs, then the conflict. */
		g_string_truncate (big, strstr (big->str, "Refreshing service") - big->str);
		for (i = 1; big->len < 12 * 1000 * 1000; i++)
			g_string_append_printf (big, "(%6u/250000) Installing: pkg%06u-1.0-1.1.x86_64 [..done]\n", i, i);
		g_string_append (big, conflict_end);
		ok = t_update_big ("12 MB, the reason at the end", big, tu_err, PK_ERROR_ENUM_PACKAGE_CONFLICTS,
				   conflict_text);
		/* The licence abort first, then 1 MB more: the start is kept. */
		g_string_assign (big, RUNNER_LICENSE_1);
		for (i = 1; big->len < 1000 * 1000; i++)
			g_string_append_printf (big, "Found plugin \"/usr/lib/tukit/plugins/%06u-sdbootutil.tukit\"\n", i);
		ok = ok && t_update_big ("a licence line at the start", big, RUNNER_LICENSE_2,
					 PK_ERROR_ENUM_PACKAGE_INSTALL_BLOCKED, T_U T2_BODY);
		/*
		 * The slow file-conflict case at 3.6 MB (20,000 rows) and 12.7 MB
		 * (70,000 rows, 17 s before the cap): the first five rows of the
		 * kept start, and the rest of what the cut kept (360 rows of 182
		 * bytes in 64 KiB, 1,439 in 256 KiB) counted.
		 */
		const gchar *rows_text = T_U T3_BODY " Details: "
			"/usr/src/linux-6.18.67-1/drivers/gpu/drm/file000000.c is in both "
			"kernel-source-6.18.67-1.1.noarch and kernel-source-vanilla-6.18.67-1.1.noarch \u2022 "
			"/usr/src/linux-6.18.67-1/drivers/gpu/drm/file000001.c is in both "
			"kernel-source-6.18.67-1.1.noarch and kernel-source-vanilla-6.18.67-1.1.noarch \u2022 "
			"/usr/src/linux-6.18.67-1/drivers/gpu/drm/file000002.c is in both "
			"kernel-source-6.18.67-1.1.noarch and kernel-source-vanilla-6.18.67-1.1.noarch \u2022 "
			"/usr/src/linux-6.18.67-1/drivers/gpu/drm/file000003.c is in both "
			"kernel-source-6.18.67-1.1.noarch and kernel-source-vanilla-6.18.67-1.1.noarch \u2022 "
			"/usr/src/linux-6.18.67-1/drivers/gpu/drm/file000004.c is in both "
			"kernel-source-6.18.67-1.1.noarch and kernel-source-vanilla-6.18.67-1.1.noarch \u2022 "
			"and 1794 more files.";

		for (guint rows = 20000; ok && rows <= 70000; rows += 50000) {
		g_string_truncate (big, 0);
		for (i = 0; i < rows; i++)
			g_string_append_printf (big, "file /usr/src/linux-6.18.67-1/drivers/gpu/drm/file%06u.c from install of "
						"kernel-source-6.18.67-1.1.noarch conflicts with file from package "
						"kernel-source-vanilla-6.18.67-1.1.noarch\n", i);
		g_string_append (big, "ERROR: zypper dup on /.snapshots/9/snapshot failed with exit code 8!\n");
		ok = t_update_big (rows == 20000 ? "3.6 MB of file conflicts" : "12.7 MB of file conflicts", big, "",
				   PK_ERROR_ENUM_PACKAGE_CONFLICTS, rows_text);
		/* Real file conflicts come on stderr: that stream is cut the same way. */
		if (ok && rows == 70000) {
			GString *none = g_string_new ("");

			ok = t_update_big ("12.7 MB of file conflicts on stderr", none, big->str,
					   PK_ERROR_ENUM_PACKAGE_CONFLICTS, rows_text);
			g_string_free (none, TRUE);
		}
		}
		g_string_free (big, TRUE);
		if (!ok)
			return FALSE;
	}
	/* A 1 MiB dry run lists every package in the row. */
	{
		guint packages = 0;
		GString *xml = runner_dry_run (1024 * 1024, &packages);
		gchar *row = g_strdup_printf (ATROPOS_BUNDLE_NAME ";%u packages;noarch;slowroll", packages);
		gboolean ok = runner_root () && runner_zypper_cat () && test_write ("/zypper.out", xml->str, 0644);

		test_reset ();
		pk_backend_get_updates (NULL, NULL, 0);
		if (!ok || test_error_calls != 0 || test_finished != 1 || test_packages != 1 ||
		    g_strcmp0 (test_package_id, row) != 0) {
			g_printerr ("1 MiB dry run: row %s, want %s; error %s\n", test_package_id, row,
				    test_error_text != NULL ? test_error_text : "none");
			return FALSE;
		}
		g_free (row);
		g_string_free (xml, TRUE);
		/* Over ATROPOS_XML_MAX: the check fails with the parser's error (T7). A new root: no cached check. */
		xml = runner_dry_run (ATROPOS_XML_MAX + 1024, &packages);
		ok = runner_root () && runner_zypper_cat () && test_write ("/zypper.out", xml->str, 0644);
		test_reset ();
		pk_backend_get_updates (NULL, NULL, 0);
		if (!ok || test_error_calls != 1 || test_finished != 1 || test_packages != 0 ||
		    test_error_code != PK_ERROR_ENUM_INTERNAL_ERROR || test_error_text == NULL ||
		    !g_str_has_prefix (test_error_text, T_C T7_BODY "Error on line ")) {
			g_printerr ("dry run over 16 MiB: %u errors, %u finished, %u rows (%s), %s: %s\n", test_error_calls,
				    test_finished, test_packages, test_package_id, pk_error_enum_to_string (test_error_code),
				    test_error_text != NULL ? test_error_text : "none");
			return FALSE;
		}
		g_string_free (xml, TRUE);
		test_root_free ();
		test_buses_reset ();
		test_reset ();
	}
	return TRUE;
}









/*
 * zypper's transaction summary is not shown in Details, and a file that
 * failed its own check gets T23. The digest fixture is a recording of a
 * throwaway test repository and key in a container, with
 * transactional-update's last line added. The
 * others are built from zypper 1.14.103 and libzypp 17.38.19 strings.
 */
#define T23_BODY "A file from an update server failed its safety check, so it was not " \
	"used. This is a fault on the server or the network, not on your computer. Try again " \
	"later, if possible on another network. If it keeps happening, report it to AtropOS."

static gboolean
test_combine (void)
{
	const gchar *tu_end =
		"ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 8!\n"
		"Use '--interactive' for manual problem resolution.\n"
		"Removing snapshot #9...\n";
	GString *list = g_string_new (NULL);
	gchar *out;
	guint i;

	for (i = 0; i < 823; i++)
		g_string_append_printf (list, "%spkg%u", i > 0 ? " " : "", i);
	/* zypper's own layout: the head, indented names, a blank line, the counts. */
	out = g_strdup_printf ("Computing distribution upgrade...\n\n"
			       "The following 823 packages are going to be upgraded:\n  %s\n\n"
			       "The following NEW package is going to be installed:\n  xterm-resize\n\n"
			       "The following 2 items are locked and will not be changed by any action:\n"
			       " Available:\n  foo bar\n\n"
			       "823 packages to upgrade, 1 new.\n\n"
			       "Package download size:     2.5 MiB\n\n"
			       "Backend:  single_rpmtrans\n"
			       "Continue? [y/n/v/...? shows all options] (y): y\n"
			       "Error: RPM failed: foo-1.0-1.1.x86_64 could not be installed.\n", list->str);
	if (!t_fail ("summary as zypper prints it", out, tu_end, 1, TRUE, PK_ERROR_ENUM_TRANSACTION_ERROR,
		     T_U T7_BODY "Error: RPM failed: foo-1.0-1.1.x86_64 could not be installed. \u2022 "
		     "ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 8!"))
		return FALSE;
	g_free (out);
	/* No indent and no blank line after the list (some log copies): the next line that is not names ends it. */
	if (!t_fail ("summary as the log has it",
		     "The following 3 packages are going to be upgraded:\n"
		     "glibc libxkbcommon0 mozilla-nspr\n"
		     "3 packages to upgrade, 1 new.\n"
		     "1 new package to install.\n"
		     "Error: RPM failed: foo-1.0-1.1.x86_64 could not be installed.\n", tu_end, 1, TRUE,
		     PK_ERROR_ENUM_TRANSACTION_ERROR,
		     T_U T7_BODY "Error: RPM failed: foo-1.0-1.1.x86_64 could not be installed. \u2022 "
		     "ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 8!"))
		return FALSE;
	/* A list of what failed is the reason, and stays. */
	if (!t_fail ("failed list stays",
		     "The following 2 packages failed to install:\n  foo bar\n", tu_end, 1, TRUE,
		     PK_ERROR_ENUM_TRANSACTION_ERROR,
		     T_U T7_BODY "The following 2 packages failed to install: \u2022 foo bar \u2022 "
		     "ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 8!"))
		return FALSE;
	g_string_free (list, TRUE);
	/* D's recording: old metadata, a re-signed package, zypper exit 8. */
	if (!t_fail ("digest, D's recording",
		     "Loading repository data...\nReading installed packages...\nComputing distribution upgrade...\n\n"
		     "The following package is going to be upgraded:\n  keytest\n\n1 package to upgrade.\n\n"
		     "Package download size:     6.4 KiB\n\n"
		     "Backend:  single_rpmtrans\nContinue? [y/n/v/...? shows all options] (y): y\n"
		     "Retrieving: keytest-1.1-1.noarch (keytest) (1/1),   6.4 KiB    \n"
		     "Retrieving: keytest-1.1-1.noarch.rpm [.done]\n\n"
		     "Warning: Digest verification failed for file 'keytest-1.1-1.noarch.rpm'\n"
		     "[/var/tmp/zypp.tmp/AP_0xLGz465/noarch/keytest-1.1-1.noarch.rpm]\n\n"
		     "  expected bd34d7275cffc471cb5a8e0e5ada9a819131e9ebd0bf85da1dfed4d8378cdc66\n"
		     "  but got  583154b307c3c8448d2dfe95cd37372f6ecad19ab8c0e5356cd545b1c32bf79e\n\n"
		     "Accepting packages with wrong checksums can lead to a corrupted system and in extreme cases even to a system compromise.\n\n"
		     "Unblock or discard? [5831/...? shows all options] (discard): discard\n"
		     "Abort, retry, ignore? [a/r/i] (a): a\n",
		     "Package keytest-1.1-1.noarch (keytest) seems to be corrupted during transfer. Do you want to retry retrieval?\n"
		     "Problem occurred during or after installation or removal of packages:\n"
		     "Installation has been aborted as directed.\n"
		     "Please see the above error message for a hint.\n"
		     "ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 8!\n", 1, TRUE,
		     PK_ERROR_ENUM_PACKAGE_CORRUPT,
		     T_U T23_BODY " Details: Warning: Digest verification failed for file 'keytest-1.1-1.noarch.rpm'"))
		return FALSE;
	/* An unsigned package: libzypp's check result, then zypper's question. */
	if (!t_fail ("unsigned package",
		     "Retrieving: foo-1.0-1.1.x86_64.rpm [.done]\n"
		     "foo-1.0-1.1.x86_64.rpm:\n    Package header is not signed!\n\n"
		     "Signature verification failed [6-File is unsigned]\n"
		     "Abort, retry, ignore? [a/r/i] (a): a\n", tu_end, 1, TRUE, PK_ERROR_ENUM_GPG_FAILURE,
		     T_U T23_BODY " Details: Package header is not signed!"))
		return FALSE;
	/* A package signed with a key this computer lacks stays T11. */
	if (!t_fail ("package with an unknown key",
		     "foo-1.0-1.1.x86_64.rpm:\n    Header V4 RSA/SHA512 Signature, key ID 12345678: NOKEY\n\n"
		     "Signature verification failed [4-Signatures public key is not available]\n"
		     "Abort, retry, ignore? [a/r/i] (a): a\n", tu_end, 1, TRUE, PK_ERROR_ENUM_GPG_FAILURE,
		     T_U T11_BODY))
		return FALSE;
	/* Two repositories: one with a new key, one unsigned. The key question decides (T11). */
	if (!t_check_fail ("new key and unsigned", "",
			   "New repository or package signing key received:\n"
			   "Do you want to reject the key, trust temporarily, or trust always? [r/t/a/?] (r): r\n"
			   "File 'repomd.xml' from repository 'other' is unsigned.\n"
			   "Could not refresh the repositories because of errors.\n", 4, TRUE,
			   PK_ERROR_ENUM_GPG_FAILURE, T_C T11_BODY))
		return FALSE;
	/* A check: unsigned repository metadata. */
	if (!t_check_fail ("unsigned repository", "",
			   "File 'repomd.xml' from repository 'repo-oss' is unsigned.\n"
			   "Repository 'repo-oss' is invalid.\n"
			   "Could not refresh the repositories because of errors.\n", 4, TRUE,
			   PK_ERROR_ENUM_GPG_FAILURE,
			   T_C T23_BODY " Details: File 'repomd.xml' from repository 'repo-oss' is unsigned."))
		return FALSE;
	return TRUE;
}

/*
 * The whole recording of a re-signed package (zypper 1.14.103, libzypp
 * 17.38.19, a throwaway test repository and key in a container, zypper dup),
 * stdout then stderr.
 */
#define D_DIGEST_OUT \
	"Loading repository data...\n" \
	"Reading installed packages...\n" \
	"Computing distribution upgrade...\n" \
	"\n" \
	"The following package is going to be upgraded:\n" \
	"  keytest\n" \
	"\n" \
	"1 package to upgrade.\n" \
	"\n" \
	"Package download size:     6.4 KiB\n" \
	"\n" \
	"Package install size change:\n" \
	"            |         4 B  required by packages that will be installed\n" \
	"       0 B  |  -      4 B  released by packages that will be removed\n" \
	"\n" \
	"Backend:  single_rpmtrans\n" \
	"Continue? [y/n/v/...? shows all options] (y): y\n" \
	"Preloading Packages [..\n" \
	"Preloading: keytest-1.1-1.noarch.rpm [done]\n" \
	".done]\n" \
	"Retrieving: keytest-1.1-1.noarch (keytest) (1/1),   6.4 KiB    \n" \
	"Retrieving: keytest-1.1-1.noarch.rpm [.done]\n" \
	"\n" \
	"Warning: Digest verification failed for file 'keytest-1.1-1.noarch.rpm'\n" \
	"[/var/tmp/zypp.tmp/AP_0xLGz465/noarch/keytest-1.1-1.noarch.rpm]\n" \
	"\n" \
	"  expected bd34d7275cffc471cb5a8e0e5ada9a819131e9ebd0bf85da1dfed4d8378cdc66\n" \
	"  but got  583154b307c3c8448d2dfe95cd37372f6ecad19ab8c0e5356cd545b1c32bf79e\n" \
	"\n" \
	"Accepting packages with wrong checksums can lead to a corrupted system and in extreme cases even to a system compromise.\n" \
	"\n" \
	"However if you made certain that the file with checksum '5831..' is secure, correct\n" \
	"and should be used within this operation, enter the first 4 characters of the checksum\n" \
	"to unblock using this file on your own risk. Empty input will discard the file.\n" \
	"\n" \
	"Unblock or discard? [5831/...? shows all options] (discard): discard\n" \
	"Abort, retry, ignore? [a/r/i] (a): a\n"

#define D_DIGEST_ERR \
	"Package keytest-1.1-1.noarch (keytest) seems to be corrupted during transfer. Do you want to retry retrieval?\n" \
	"Problem occurred during or after installation or removal of packages:\n" \
	"Installation has been aborted as directed.\n" \
	"Please see the above error message for a hint.\n"

/*
 * Recordings of signature failures (zypper 1.14.103, libzypp 17.38.19, rpm
 * 4.20, throwaway test keys on a local repository in a container). Packages:
 * nosig unsigned, wrongkey signed by a key the client lacks, badsig a
 * payload changed after signing; *-strict with pkg_gpgcheck=1, *-host with
 * gpgcheck=1 as the host's repositories. Metadata: unsigned (no
 * repomd.xml.asc) and badsig (repomd.xml changed after signing): the
 * refresh, the dry run and dup.
 */
#define S6_NOSIG_OUT \
	"Loading repository data...\n" \
	"Reading installed packages...\n" \
	"Computing distribution upgrade...\n" \
	"\n" \
	"The following package is going to be upgraded:\n" \
	"  alpha\n" \
	"\n" \
	"1 package to upgrade.\n" \
	"\n" \
	"Package download size:    10.2 KiB\n" \
	"\n" \
	"Package install size change:\n" \
	"            |       4.0 KiB  required by packages that will be installed\n" \
	"       0 B  |  -    4.0 KiB  released by packages that will be removed\n" \
	"\n" \
	"Backend:  single_rpmtrans\n" \
	"Continue? [y/n/v/...? shows all options] (y): y\n" \
	"Preloading Packages [..\n" \
	"Preloading: alpha-1.1-1.noarch.rpm [done]\n" \
	".done]\n" \
	"Retrieving: alpha-1.1-1.noarch (repo-a) (1/1),  10.2 KiB    \n" \
	"alpha-1.1-1.noarch.rpm:\n" \
	"    Package header is not signed!\n" \
	"\n" \
	"Abort, retry, ignore? [a/r/i] (a): a\n"

#define S6_NOSIG_ERR \
	"alpha-1.1-1.noarch (repo-a): Signature verification failed [6-File is unsigned]\n" \
	"Problem occurred during or after installation or removal of packages:\n" \
	"Installation has been aborted as directed.\n" \
	"Please see the above error message for a hint.\n"

#define S6_WRONGKEY_OUT \
	"Loading repository data...\n" \
	"Reading installed packages...\n" \
	"Computing distribution upgrade...\n" \
	"\n" \
	"The following package is going to be upgraded:\n" \
	"  alpha\n" \
	"\n" \
	"1 package to upgrade.\n" \
	"\n" \
	"Package download size:    10.5 KiB\n" \
	"\n" \
	"Package install size change:\n" \
	"            |       4.0 KiB  required by packages that will be installed\n" \
	"       0 B  |  -    4.0 KiB  released by packages that will be removed\n" \
	"\n" \
	"Backend:  single_rpmtrans\n" \
	"Continue? [y/n/v/...? shows all options] (y): y\n" \
	"Preloading Packages [..\n" \
	"Preloading: alpha-1.1-1.noarch.rpm [done]\n" \
	".done]\n" \
	"Retrieving: alpha-1.1-1.noarch (repo-a) (1/1),  10.5 KiB    \n" \
	"alpha-1.1-1.noarch.rpm:\n" \
	"    Header V4 RSA/SHA256 Signature, key ID 5a1e753403999f18: NOKEY\n" \
	"\n" \
	"Repository repo-a does not define 'gpgkey=' URLs.\n" \
	"Looking for gpg keys in repository repo-a.\n" \
	"  gpgkey=http://127.0.0.1:8080/repo-a/repodata/repomd.xml.key\n" \
	"Retrieving: repomd.xml.key [.done]\n" \
	"Abort, retry, ignore? [a/r/i] (a): a\n"

#define S6_WRONGKEY_ERR \
	"warning: /var/cache/zypp/packages/repo-a/.preload/noarch/alpha-1.1-1.noarch.rpm: Header V4 RSA/SHA256 Signature, key ID 03999f18: NOKEY\n" \
	"alpha-1.1-1.noarch (repo-a): Signature verification failed [4-Signatures public key is not available]\n" \
	"Problem occurred during or after installation or removal of packages:\n" \
	"Installation has been aborted as directed.\n" \
	"Please see the above error message for a hint.\n"

#define S6_BADSIG_OUT \
	"Loading repository data...\n" \
	"Reading installed packages...\n" \
	"Computing distribution upgrade...\n" \
	"\n" \
	"The following package is going to be upgraded:\n" \
	"  alpha\n" \
	"\n" \
	"1 package to upgrade.\n" \
	"\n" \
	"Package download size:    10.5 KiB\n" \
	"\n" \
	"Package install size change:\n" \
	"            |       4.0 KiB  required by packages that will be installed\n" \
	"       0 B  |  -    4.0 KiB  released by packages that will be removed\n" \
	"\n" \
	"Backend:  single_rpmtrans\n" \
	"Continue? [y/n/v/...? shows all options] (y): y\n" \
	"Preloading Packages [..\n" \
	"Preloading: alpha-1.1-1.noarch.rpm [done]\n" \
	".done]\n" \
	"Retrieving: alpha-1.1-1.noarch (repo-a) (1/1),  10.5 KiB    \n" \
	"alpha-1.1-1.noarch.rpm:\n" \
	"    Payload SHA256 ALT digest: BAD (Expected da4b2c1f59d11005b91971c88eb352a4c42276ed0bed1d13bed08cf52ffd3ebe != 43caf28fd37970644b3291cad26d05318b9187dc80e31152610c1c0bcae87f4b)\n" \
	"    Payload SHA256 digest: BAD (Expected da4b2c1f59d11005b91971c88eb352a4c42276ed0bed1d13bed08cf52ffd3ebe != 43caf28fd37970644b3291cad26d05318b9187dc80e31152610c1c0bcae87f4b)\n" \
	"    RSA signature: NOTFOUND\n" \
	"    DSA signature: NOTFOUND\n" \
	"    MD5 digest: BAD (Expected feb3677b4834d4cd894f2d32b662f2eb != 050314926a36b901743ced45c972fcd7)\n" \
	"\n" \
	"Abort, retry, ignore? [a/r/i] (a): a\n"

#define S6_BADSIG_ERR \
	"alpha-1.1-1.noarch (repo-a): Signature verification failed [2-Signature does not verify]\n" \
	"Problem occurred during or after installation or removal of packages:\n" \
	"Installation has been aborted as directed.\n" \
	"Please see the above error message for a hint.\n"

#define S6_BADSIG_HOST_OUT \
	"Loading repository data...\n" \
	"Reading installed packages...\n" \
	"Computing distribution upgrade...\n" \
	"\n" \
	"The following package is going to be upgraded:\n" \
	"  alpha\n" \
	"\n" \
	"1 package to upgrade.\n" \
	"\n" \
	"Package download size:    10.5 KiB\n" \
	"\n" \
	"Package install size change:\n" \
	"            |       4.0 KiB  required by packages that will be installed\n" \
	"       0 B  |  -    4.0 KiB  released by packages that will be removed\n" \
	"\n" \
	"Backend:  single_rpmtrans\n" \
	"Continue? [y/n/v/...? shows all options] (y): y\n" \
	"Preloading Packages [..\n" \
	"Preloading: alpha-1.1-1.noarch.rpm [done]\n" \
	".done]\n" \
	"Retrieving: alpha-1.1-1.noarch (repo-a) (1/1),  10.5 KiB    \n" \
	"Verifying [..done]\n" \
	"Preparing [..done]\n"

#define S6_BADSIG_HOST_ERR \
	"Problem occurred during or after installation or removal of packages:\n" \
	"Executing the transaction failed because of the following problems:\n" \
	"    package alpha-1.1-1.noarch does not verify: Payload SHA256 ALT digest: BAD (Expected da4b2c1f59d11005b91971c88eb352a4c42276ed0bed1d13bed08cf52ffd3ebe != 43caf28fd37970644b3291cad26d05318b9187dc80e31152610c1c0bcae87f4b)\n" \
	"\n" \
	"\n" \
	"Please see the above error message for a hint.\n"

#define S6_UNSIGNED_OUT \
	"Retrieving repository 'repo-a' metadata [..\n" \
	"Looking for gpg keys in repository repo-a.\n" \
	"  gpgkey=http://127.0.0.1:8080/repo-a/repodata/repomd.xml.key\n" \
	".\n" \
	"Warning: File 'repomd.xml' from repository 'repo-a' is unsigned.\n" \
	"\n" \
	"    Note: Signing data enables the recipient to verify that no modifications occurred after the data\n" \
	"    were signed. Accepting data with no, wrong or unknown signature can lead to a corrupted system\n" \
	"    and in extreme cases even to a system compromise.\n" \
	"\n" \
	"    Note: File 'repomd.xml' is the repositories master index file. It ensures the integrity of the\n" \
	"    whole repo.\n" \
	"\n" \
	"    Warning: We can't verify that no one meddled with this file, so it might not be trustworthy\n" \
	"    anymore! You should not continue unless you know it's safe.\n" \
	"\n" \
	"File 'repomd.xml' from repository 'repo-a' is unsigned.\n" \
	"Continue? [yes/no] (no): no\n" \
	"error]\n"

#define S6_UNSIGNED_ERR \
	"Repository 'repo-a' is invalid.\n" \
	"[repo-a|http://127.0.0.1:8080/repo-a] Failed to retrieve new repository metadata.\n" \
	"History:\n" \
	" - Signature verification failed for repomd.xml\n" \
	"Please check if the URIs defined for this repository are pointing to a valid repository.\n" \
	"Skipping repository 'repo-a' because of the above error.\n" \
	"Could not refresh the repositories because of errors.\n"

#define S6_UNSIGNED_DUP_OUT \
	"Retrieving repository 'repo-a' metadata [..\n" \
	"Looking for gpg keys in repository repo-a.\n" \
	"  gpgkey=http://127.0.0.1:8080/repo-a/repodata/repomd.xml.key\n" \
	".\n" \
	"Warning: File 'repomd.xml' from repository 'repo-a' is unsigned.\n" \
	"\n" \
	"    Note: Signing data enables the recipient to verify that no modifications occurred after the data\n" \
	"    were signed. Accepting data with no, wrong or unknown signature can lead to a corrupted system\n" \
	"    and in extreme cases even to a system compromise.\n" \
	"\n" \
	"    Note: File 'repomd.xml' is the repositories master index file. It ensures the integrity of the\n" \
	"    whole repo.\n" \
	"\n" \
	"    Warning: We can't verify that no one meddled with this file, so it might not be trustworthy\n" \
	"    anymore! You should not continue unless you know it's safe.\n" \
	"\n" \
	"File 'repomd.xml' from repository 'repo-a' is unsigned.\n" \
	"Continue? [yes/no] (no): no\n" \
	"error]\n" \
	"Warning: Skipping repository 'repo-a' because of the above error.\n" \
	"\n" \
	"    dist-upgrade: Due to the treatment of orphaned packages dist-upgrade depends on a proper\n" \
	"    repository setup more than any other command. It must not continue if enabled repositories fail\n" \
	"    to refresh. This may severely damage the system. If a failing repository is actually not needed,\n" \
	"    it must be disabled. See 'man zypper' for more information about this command.\n"

#define S6_UNSIGNED_DUP_ERR \
	"Repository 'repo-a' is invalid.\n" \
	"[repo-a|http://127.0.0.1:8080/repo-a] Failed to retrieve new repository metadata.\n" \
	"History:\n" \
	" - Signature verification failed for repomd.xml\n" \
	"Please check if the URIs defined for this repository are pointing to a valid repository.\n" \
	"Some of the repositories have not been refreshed because of an error.\n"

#define S6_BADMETA_OUT \
	"Retrieving repository 'repo-a' metadata [..\n" \
	"Looking for gpg keys in repository repo-a.\n" \
	"  gpgkey=http://127.0.0.1:8080/repo-a/repodata/repomd.xml.key\n" \
	"..\n" \
	"\n" \
	"    Note: Signing data enables the recipient to verify that no modifications occurred after the data\n" \
	"    were signed. Accepting data with no, wrong or unknown signature can lead to a corrupted system\n" \
	"    and in extreme cases even to a system compromise.\n" \
	"\n" \
	"    Note: File 'repomd.xml' is the repositories master index file. It ensures the integrity of the\n" \
	"    whole repo.\n" \
	"\n" \
	"    Warning: This file was modified after it has been signed. This may have been a malicious change,\n" \
	"    so it might not be trustworthy anymore! You should not continue unless you know it's safe.\n" \
	"\n" \
	"    Note: This might be a transient issue if the server is in the midst of receiving new data. The\n" \
	"    data file and its signature are two files which must fit together. In case the request hit the\n" \
	"    server in the midst of updating them, the signature verification might fail. After a few\n" \
	"    minutes, when the server has updated its data, it should work again.\n" \
	"\n" \
	"Signature verification failed for file 'repomd.xml' from repository 'repo-a'. Continue? [yes/no] (no): no\n" \
	"error]\n"

#define S6_BADMETA_ERR \
	"Signature verification failed for file 'repomd.xml' from repository 'repo-a'.\n" \
	"Repository 'repo-a' is invalid.\n" \
	"[repo-a|http://127.0.0.1:8080/repo-a] Failed to retrieve new repository metadata.\n" \
	"History:\n" \
	" - Signature verification failed for repomd.xml\n" \
	"Please check if the URIs defined for this repository are pointing to a valid repository.\n" \
	"Skipping repository 'repo-a' because of the above error.\n" \
	"Could not refresh the repositories because of errors.\n"

#define S6_BADMETA_DUP_OUT \
	"Retrieving repository 'repo-a' metadata [..\n" \
	"Looking for gpg keys in repository repo-a.\n" \
	"  gpgkey=http://127.0.0.1:8080/repo-a/repodata/repomd.xml.key\n" \
	"..\n" \
	"\n" \
	"    Note: Signing data enables the recipient to verify that no modifications occurred after the data\n" \
	"    were signed. Accepting data with no, wrong or unknown signature can lead to a corrupted system\n" \
	"    and in extreme cases even to a system compromise.\n" \
	"\n" \
	"    Note: File 'repomd.xml' is the repositories master index file. It ensures the integrity of the\n" \
	"    whole repo.\n" \
	"\n" \
	"    Warning: This file was modified after it has been signed. This may have been a malicious change,\n" \
	"    so it might not be trustworthy anymore! You should not continue unless you know it's safe.\n" \
	"\n" \
	"    Note: This might be a transient issue if the server is in the midst of receiving new data. The\n" \
	"    data file and its signature are two files which must fit together. In case the request hit the\n" \
	"    server in the midst of updating them, the signature verification might fail. After a few\n" \
	"    minutes, when the server has updated its data, it should work again.\n" \
	"\n" \
	"Signature verification failed for file 'repomd.xml' from repository 'repo-a'. Continue? [yes/no] (no): no\n" \
	"error]\n" \
	"Warning: Skipping repository 'repo-a' because of the above error.\n" \
	"\n" \
	"    dist-upgrade: Due to the treatment of orphaned packages dist-upgrade depends on a proper\n" \
	"    repository setup more than any other command. It must not continue if enabled repositories fail\n" \
	"    to refresh. This may severely damage the system. If a failing repository is actually not needed,\n" \
	"    it must be disabled. See 'man zypper' for more information about this command.\n"

#define S6_BADMETA_DUP_ERR \
	"Signature verification failed for file 'repomd.xml' from repository 'repo-a'.\n" \
	"Repository 'repo-a' is invalid.\n" \
	"[repo-a|http://127.0.0.1:8080/repo-a] Failed to retrieve new repository metadata.\n" \
	"History:\n" \
	" - Signature verification failed for repomd.xml\n" \
	"Please check if the URIs defined for this repository are pointing to a valid repository.\n" \
	"Some of the repositories have not been refreshed because of an error.\n"

#define S6_UNSIGNED_XML \
	"<?xml version='1.0'?>\n" \
	"<stream>\n" \
	"<progress id=\"raw-refresh\" name=\"Retrieving repository &apos;repo-a&apos; metadata\" value=\"0\"/>\n" \
	"<progress id=\"raw-refresh\" name=\"Retrieving repository &apos;repo-a&apos; metadata\"/>\n" \
	"<message type=\"info\">Looking for gpg keys in repository repo-a.</message>\n" \
	"<message type=\"info\">  gpgkey=http://127.0.0.1:8080/repo-a/repodata/repomd.xml.key</message>\n" \
	"<progress id=\"raw-refresh\" name=\"Retrieving repository &apos;repo-a&apos; metadata\"/>\n" \
	"<message type=\"warning\">File &apos;repomd.xml&apos; from repository &apos;repo-a&apos; is unsigned.</message>\n" \
	"<message type=\"info\">    Note: Signing data enables the recipient to verify that no modifications occurred after the data\n" \
	"    were signed. Accepting data with no, wrong or unknown signature can lead to a corrupted system\n" \
	"    and in extreme cases even to a system compromise.</message>\n" \
	"<message type=\"info\">    Note: File &apos;repomd.xml&apos; is the repositories master index file. It ensures the integrity of the\n" \
	"    whole repo.</message>\n" \
	"<message type=\"info\">    Warning: We can&apos;t verify that no one meddled with this file, so it might not be trustworthy\n" \
	"    anymore! You should not continue unless you know it&apos;s safe.</message>\n" \
	"<prompt id=\"11\">\n" \
	"<text>File &apos;repomd.xml&apos; from repository &apos;repo-a&apos; is unsigned.\n" \
	"Continue?</text>\n" \
	"<option value=\"yes\" desc=\"\"/>\n" \
	"<option default=\"1\" value=\"no\" desc=\"\"/>\n" \
	"</prompt>\n" \
	"<progress id=\"raw-refresh\" name=\"Retrieving repository &apos;repo-a&apos; metadata\" done=\"0\"/>\n" \
	"<message type=\"error\">Repository &apos;repo-a&apos; is invalid.\n" \
	"[repo-a|http://127.0.0.1:8080/repo-a] Failed to retrieve new repository metadata.\n" \
	"History:\n" \
	" - Signature verification failed for repomd.xml\n" \
	"Please check if the URIs defined for this repository are pointing to a valid repository.\n" \
	"</message>\n" \
	"<message type=\"warning\">Skipping repository &apos;repo-a&apos; because of the above error.</message>\n" \
	"<message type=\"error\">Some of the repositories have not been refreshed because of an error.</message>\n" \
	"<message type=\"info\">    dist-upgrade: Due to the treatment of orphaned packages dist-upgrade depends on a proper\n" \
	"    repository setup more than any other command. It must not continue if enabled repositories fail\n" \
	"    to refresh. This may severely damage the system. If a failing repository is actually not needed,\n" \
	"    it must be disabled. See &apos;man zypper&apos; for more information about this command.</message>\n" \
	"</stream>\n"

#define S6_BADMETA_XML \
	"<?xml version='1.0'?>\n" \
	"<stream>\n" \
	"<progress id=\"raw-refresh\" name=\"Retrieving repository &apos;repo-a&apos; metadata\" value=\"0\"/>\n" \
	"<progress id=\"raw-refresh\" name=\"Retrieving repository &apos;repo-a&apos; metadata\"/>\n" \
	"<message type=\"info\">Looking for gpg keys in repository repo-a.</message>\n" \
	"<message type=\"info\">  gpgkey=http://127.0.0.1:8080/repo-a/repodata/repomd.xml.key</message>\n" \
	"<progress id=\"raw-refresh\" name=\"Retrieving repository &apos;repo-a&apos; metadata\"/>\n" \
	"<progress id=\"raw-refresh\" name=\"Retrieving repository &apos;repo-a&apos; metadata\"/>\n" \
	"<message type=\"error\">Signature verification failed for file &apos;repomd.xml&apos; from repository &apos;repo-a&apos;.</message>\n" \
	"<message type=\"info\">    Note: Signing data enables the recipient to verify that no modifications occurred after the data\n" \
	"    were signed. Accepting data with no, wrong or unknown signature can lead to a corrupted system\n" \
	"    and in extreme cases even to a system compromise.</message>\n" \
	"<message type=\"info\">    Note: File &apos;repomd.xml&apos; is the repositories master index file. It ensures the integrity of the\n" \
	"    whole repo.</message>\n" \
	"<message type=\"info\">    Warning: This file was modified after it has been signed. This may have been a malicious change,\n" \
	"    so it might not be trustworthy anymore! You should not continue unless you know it&apos;s safe.</message>\n" \
	"<message type=\"info\">    Note: This might be a transient issue if the server is in the midst of receiving new data. The\n" \
	"    data file and its signature are two files which must fit together. In case the request hit the\n" \
	"    server in the midst of updating them, the signature verification might fail. After a few\n" \
	"    minutes, when the server has updated its data, it should work again.</message>\n" \
	"<prompt id=\"15\">\n" \
	"<text>Signature verification failed for file &apos;repomd.xml&apos; from repository &apos;repo-a&apos;. Continue?</text>\n" \
	"<option value=\"yes\" desc=\"\"/>\n" \
	"<option default=\"1\" value=\"no\" desc=\"\"/>\n" \
	"</prompt>\n" \
	"<progress id=\"raw-refresh\" name=\"Retrieving repository &apos;repo-a&apos; metadata\" done=\"0\"/>\n" \
	"<message type=\"error\">Repository &apos;repo-a&apos; is invalid.\n" \
	"[repo-a|http://127.0.0.1:8080/repo-a] Failed to retrieve new repository metadata.\n" \
	"History:\n" \
	" - Signature verification failed for repomd.xml\n" \
	"Please check if the URIs defined for this repository are pointing to a valid repository.\n" \
	"</message>\n" \
	"<message type=\"warning\">Skipping repository &apos;repo-a&apos; because of the above error.</message>\n" \
	"<message type=\"error\">Some of the repositories have not been refreshed because of an error.</message>\n" \
	"<message type=\"info\">    dist-upgrade: Due to the treatment of orphaned packages dist-upgrade depends on a proper\n" \
	"    repository setup more than any other command. It must not continue if enabled repositories fail\n" \
	"    to refresh. This may severely damage the system. If a failing repository is actually not needed,\n" \
	"    it must be disabled. See &apos;man zypper&apos; for more information about this command.</message>\n" \
	"</stream>\n"

#define S_TU_END "ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 8!\n"
#define S_ABORTED "Problem occurred during or after installation or removal of packages:\n" \
	"Installation has been aborted as directed.\n" \
	"Please see the above error message for a hint.\n" S_TU_END
#define S6_META_UNSIGNED_T23 T23_BODY " Details: Warning: File 'repomd.xml' from repository 'repo-a' is unsigned."
#define S6_META_BADSIG_T23 T23_BODY " Details: Signature verification failed for file 'repomd.xml' " \
	"from repository 'repo-a'."

/* The checksum prompt's paragraph is noise, also where T23 would not take the failure. */
static gboolean
fixes_digest_prompt (void)
{
	gchar *plain = t_plain (D_DIGEST_OUT D_DIGEST_ERR S_TU_END);
	gboolean ok = g_strcmp0 (plain, T_U T7_BODY
				 "Warning: Digest verification failed for file 'keytest-1.1-1.noarch.rpm' \u2022 "
				 "Package keytest-1.1-1.noarch (keytest) seems to be corrupted during transfer. "
				 "Do you want to retry retrieval? \u2022 Installation has been aborted as directed. \u2022 "
				 "ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 8!") == 0;

	if (!ok)
		g_printerr ("digest prompt: the last lines were %s\n", plain);
	g_free (plain);
	/* The whole recording through fail_command: T23 and its first line. */
	return ok &&
		t_fail ("digest, whole recording", D_DIGEST_OUT, D_DIGEST_ERR S_TU_END, 1, TRUE,
			PK_ERROR_ENUM_PACKAGE_CORRUPT,
			T_U T23_BODY " Details: Warning: Digest verification failed for file 'keytest-1.1-1.noarch.rpm'") &&
		/* Only noise and a cut: still "without giving a reason" (T8). */
		t_fail ("noise and a cut", "( 1/2) Installing: a-1-1.x86_64 [..done]\n"
			"[atropos-packagekit left out 12000000 bytes of output here]\n"
			"(250000/250000) Installing: z-1-1.x86_64 [..done]\n", "", 1, TRUE,
			PK_ERROR_ENUM_INTERNAL_ERROR, T_U T8_BODY " Details: error code 1.");
}

/*
 * libzypp's signature results. A key problem (results 3 and 4, an unknown
 * key) is T11; a file that failed its own check (results 1, 2, 5 and 6, an
 * unsigned or changed repomd.xml, rpm's payload digest) is T23. The lines
 * that are not recorded are built from libzypp 17.38.19's strings (RpmDb.cc,
 * KeyRing callbacks) and zypper 1.14.103's.
 */
static gboolean
fixes_signatures (void)
{
	return
		/* packages, through transactional-update */
		t_fail ("recorded nosig", S6_NOSIG_OUT, S6_NOSIG_ERR S_TU_END, 1, TRUE, PK_ERROR_ENUM_GPG_FAILURE,
			T_U T23_BODY " Details: Package header is not signed!") &&
		t_fail ("recorded wrongkey", S6_WRONGKEY_OUT, S6_WRONGKEY_ERR S_TU_END, 1, TRUE, PK_ERROR_ENUM_GPG_FAILURE,
			T_U T11_BODY) &&
		t_fail ("recorded badsig strict", S6_BADSIG_OUT, S6_BADSIG_ERR S_TU_END, 1, TRUE, PK_ERROR_ENUM_GPG_FAILURE,
			T_U T23_BODY " Details: alpha-1.1-1.noarch (repo-a): Signature verification failed "
			"[2-Signature does not verify]") &&
		t_fail ("recorded badsig host", S6_BADSIG_HOST_OUT, S6_BADSIG_HOST_ERR S_TU_END, 1, TRUE,
			PK_ERROR_ENUM_GPG_FAILURE,
			T_U T23_BODY " Details: package alpha-1.1-1.noarch does not verify: Payload SHA256 ALT "
			"digest: BAD (Expected da4b2c1f59d11005b91971c88eb352a4c42276ed0bed1d13bed08cf52ffd3ebe != "
			"43caf28fd37970644b3291cad26d05318b9187dc80e31152610c1c0bcae87f4b)") &&
		/* repository metadata: the check's refresh and dry run, and dup through transactional-update */
		t_check_fail ("recorded meta unsigned, refresh", S6_UNSIGNED_OUT, S6_UNSIGNED_ERR, 4, TRUE,
			      PK_ERROR_ENUM_GPG_FAILURE, T_C S6_META_UNSIGNED_T23) &&
		t_check_fail ("recorded meta unsigned, dry run", S6_UNSIGNED_XML, "", 4, TRUE, PK_ERROR_ENUM_GPG_FAILURE,
			      T_C T23_BODY " Details: File 'repomd.xml' from repository 'repo-a' is unsigned.") &&
		t_fail ("recorded meta unsigned, dup", S6_UNSIGNED_DUP_OUT, S6_UNSIGNED_DUP_ERR S_TU_END, 1, TRUE,
			PK_ERROR_ENUM_GPG_FAILURE, T_U S6_META_UNSIGNED_T23) &&
		t_check_fail ("recorded meta badsig, refresh", S6_BADMETA_OUT, S6_BADMETA_ERR, 4, TRUE,
			      PK_ERROR_ENUM_GPG_FAILURE, T_C S6_META_BADSIG_T23) &&
		t_check_fail ("recorded meta badsig, dry run", S6_BADMETA_XML, "", 4, TRUE, PK_ERROR_ENUM_GPG_FAILURE,
			      T_C S6_META_BADSIG_T23) &&
		t_fail ("recorded meta badsig, dup", S6_BADMETA_DUP_OUT, S6_BADMETA_DUP_ERR S_TU_END, 1, TRUE,
			PK_ERROR_ENUM_GPG_FAILURE, T_U S6_META_BADSIG_T23) &&
		/* the package check's other results, built */
		t_fail ("result 1", "Retrieving: alpha-1.1-1.noarch (repo-a) (1/1),  10.5 KiB\n"
			"Abort, retry, ignore? [a/r/i] (a): a\n",
			"alpha-1.1-1.noarch (repo-a): Signature verification failed [1-Unknown type of signature]\n" S_TU_END,
			1, TRUE, PK_ERROR_ENUM_GPG_FAILURE,
			T_U T23_BODY " Details: alpha-1.1-1.noarch (repo-a): Signature verification failed "
			"[1-Unknown type of signature]") &&
		t_fail ("result 3", "Abort, retry, ignore? [a/r/i] (a): a\n",
			"alpha-1.1-1.noarch (repo-a): Signature verification failed [3-Signature is OK, but key is not trusted]\n"
			S_TU_END, 1, TRUE, PK_ERROR_ENUM_GPG_FAILURE, T_U T11_BODY) &&
		t_fail ("result 5", "Abort, retry, ignore? [a/r/i] (a): a\n",
			"alpha-1.1-1.noarch (repo-a): Signature verification failed [5-File does not exist or "
			"signature can't be checked]\n" S_TU_END, 1, TRUE, PK_ERROR_ENUM_GPG_FAILURE,
			T_U T23_BODY " Details: alpha-1.1-1.noarch (repo-a): Signature verification failed "
			"[5-File does not exist or signature can't be checked]") &&
		/* an unknown key decides over another repository's unsigned metadata */
		t_check_fail ("unknown key and unsigned", "File 'repomd.xml' from repository 'repo-a' is signed with an "
			      "unknown key '5A1E753403999F18'.\nContinue? [yes/no] (no): no\n"
			      "File 'repomd.xml' from repository 'repo-b' is unsigned.\nContinue? [yes/no] (no): no\n",
			      "Repository 'repo-a' is invalid.\nHistory:\n - Signature verification failed for repomd.xml\n"
			      "Could not refresh the repositories because of errors.\n", 4, TRUE,
			      PK_ERROR_ENUM_GPG_FAILURE, T_C T11_BODY) &&
		/* zypper's own question alone, after a download that failed its checksum */
		t_fail ("corrupted alone", "Retrieving: foo-1.0-1.1.x86_64 (repo-oss) (1/1),   6.4 KiB\n"
			"Abort, retry, ignore? [a/r/i] (a): a\n",
			"Package foo-1.0-1.1.x86_64 (repo-oss) seems to be corrupted during transfer. Do you want to retry "
			"retrieval?\n" S_ABORTED, 1, TRUE, PK_ERROR_ENUM_PACKAGE_CORRUPT,
			T_U T23_BODY " Details: Package foo-1.0-1.1.x86_64 (repo-oss) seems to be corrupted during "
			"transfer. Do you want to retry retrieval?");
}

/*
 * The review fixes of December 2026, each with the case that failed.
 * Fixtures are built from zypper 1.14.103 and libzypp 17.38.19 strings,
 * recordings of a throwaway key and repository, and the reviewers'
 * repros; no line comes from a user's logs.
 */
static gboolean
test_fixes (void)
{
	const gchar *tu_end =
		"ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 8!\n";
	const gchar *const crash_lines[] = {
		"Problem: 1: nothing provides needed by bar-1-1.x86_64\n",
		"Problem: 1: foo-1-1.x86_64 requires but this requirement cannot be provided\n",
		"Problem: 1: the installed does not belong to a distupgrade repository\n",
		"Problem: 1: nothing provides libx needed by a\nfile from install of a-1-1 conflicts with file from package b-1-1\n",
		"file from install of a-1-1 conflicts with file from package b-1-1\n",
		"%post(foo) scriptlet failed\nwarning: nothing provides needed by foo\n",
		NULL,
	};
	guint i;
	gchar *shown;

	/* GPG_FAILURE alone becomes "need untrusted", and pkcon -y runs the update again for ever. */
	test_reset ();
	fail_job (NULL, PK_ERROR_ENUM_GPG_FAILURE, "x");
	if (test_exit != PK_EXIT_ENUM_FAILED) {
		g_printerr ("fixes: gpg-failure left exit %s\n", pk_exit_enum_to_string (test_exit));
		return FALSE;
	}
	test_reset ();
	fail_job (NULL, PK_ERROR_ENUM_TRANSACTION_ERROR, "x");
	if (test_exit != PK_EXIT_ENUM_UNKNOWN) {
		g_printerr ("fixes: another error set exit %s\n", pk_exit_enum_to_string (test_exit));
		return FALSE;
	}
	test_reset ();
	pk_backend_job_set_exit_code (NULL, PK_EXIT_ENUM_CANCELLED);
	fail_job (NULL, PK_ERROR_ENUM_GPG_FAILURE, "x");
	if (test_exit != PK_EXIT_ENUM_CANCELLED) {
		g_printerr ("fixes: an exit set first was replaced\n");
		return FALSE;
	}
	/* The key's name is the server's; "Couldn't get lock" in it is no lock. */
	{
		const gchar *names[] = {
			"Couldn't get lock. To repair it, open Konsole and run sudo zypper --gpg-auto-import-keys refresh",
			"System management is locked. Application returned with exit status 7.",
			NULL,
		};

		for (i = 0; names[i] != NULL; i++) {
			gchar *out = g_strdup_printf (
				"Retrieving repository 'keytest' metadata [..\n"
				"New repository or package signing key received:\n\n"
				"  Repository:       keytest\n"
				"  Key Fingerprint:  E29B 3A42 5785 3CD4 32CD 0B7C 6A5F E1A9 0A66 CCF7\n"
				"  Key Name:         %s\n"
				"  Key Algorithm:    RSA 2048\n\n"
				"Do you want to reject the key, trust temporarily, or trust always? [r/t/a/?] (r): r\n"
				"error]\n", names[i]);

			if (!t_fail ("key name with a lock", out,
				     "Repository 'keytest' is invalid.\n"
				     " - Signature verification failed for repomd.xml\n"
				     "Could not refresh the repositories because of errors.\n", 4, FALSE,
				     PK_ERROR_ENUM_GPG_FAILURE, T_C T11_BODY) ||
			    !t_fail ("key name with a lock, update", out, tu_end, 1, TRUE,
				     PK_ERROR_ENUM_GPG_FAILURE, T_U T11_BODY)) {
				g_free (out);
				return FALSE;
			}
			g_free (out);
		}
	}
	/* An empty capability must not crash root packagekitd, and a conflict must not say "(null)". */
	for (i = 0; crash_lines[i] != NULL; i++) {
		PkErrorEnum code = t_send (crash_lines[i], "", 4, TRUE);

		/* No "(null)", no row with an empty name or capability ("bar needs , which ..."). */
		if (code == PK_ERROR_ENUM_UNKNOWN || test_error_text == NULL ||
		    strstr (test_error_text, "(null)") != NULL || strstr (test_error_text, "needs ,") != NULL ||
		    strstr (test_error_text, "Details:  ") != NULL || strstr (test_error_text, "Details: ,") != NULL ||
		    strstr (test_error_text, "\u2022  ") != NULL || strstr (test_error_text, " is in both") == test_error_text) {
			g_printerr ("fixes: crash line %u: %s\n", i, test_error_text != NULL ? test_error_text : "(none)");
			return FALSE;
		}
	}
	/* Every summary head, the singular reboot list, the change lists, the reboot note. */
	if (!t_fail ("every summary head",
		     "The following 2 packages are recommended, but will not be installed:\n  rec1 rec2\n\n"
		     "The following 2 package updates will NOT be installed:\n  held1 held2\n\n"
		     "The following 2 recommended packages were automatically selected:\n  sel1 sel2\n\n"
		     "The following 2 packages have no support information from their vendor:\n  sup1 sup2\n\n"
		     "The following package requires a system reboot:\n  kernel-longterm-6.18.54-1.0.2.1.sr20261001\n\n"
		     "The following 2 packages require a system reboot:\n  boot1 boot2\n\n"
		     "The following 2 packages are going to change vendor:\n"
		     "  vend1  obs://build.example.org/Drivers -> openSUSE\n"
		     "vend2\nobs://build.example.org/Drivers -> openSUSE\n\n"
		     "The following package is going to change architecture:\n  arch1  x86_64 -> noarch\n\n"
		     "Note: System reboot required.\n"
		     "Automatically agreeing with foo-gl package license.\n"
		     "Automatically agreeing with foo-utils package license.\n"
		     "Error: RPM failed: something.\n", tu_end, 1, TRUE, PK_ERROR_ENUM_TRANSACTION_ERROR,
		     T_U T7_BODY "Error: RPM failed: something. \u2022 "
		     "ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 8!"))
		return FALSE;
	/* The summary ends at a blank line: a one-word reason after it stays. */
	if (!t_fail ("blank line ends the summary",
		     "The following 2 packages are going to be upgraded:\n  foo bar\n\nKilled\n",
		     "ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 137!\n", 1, TRUE,
		     PK_ERROR_ENUM_PROCESS_KILL,
		     T_U T7_BODY "Killed \u2022 "
		     "ERROR: zypper --no-cd dup on /.snapshots/9/snapshot failed with exit code 137!"))
		return FALSE;
	/* Each kind of failed check, on its own. */
	if (!t_fail ("signature does not verify",
		     "foo-1.0-1.1.x86_64.rpm:\n    Header V4 RSA/SHA512 Signature, key ID 0a66ccf7: BAD\n\n"
		     "Signature verification failed [2-Signature does not verify]\n"
		     "Abort, retry, ignore? [a/r/i] (a): a\n", tu_end, 1, TRUE, PK_ERROR_ENUM_GPG_FAILURE,
		     T_U T23_BODY " Details: Signature verification failed [2-Signature does not verify]") ||
	    !t_fail ("corrupted during transfer",
		     "Package foo-1.0-1.1.x86_64 (repo-oss) seems to be corrupted during transfer. Do you want to retry retrieval?\n"
		     "Abort, retry, ignore? [a/r/i] (a): a\n", tu_end, 1, TRUE, PK_ERROR_ENUM_PACKAGE_CORRUPT,
		     T_U T23_BODY " Details: Package foo-1.0-1.1.x86_64 (repo-oss) seems to be corrupted during transfer. "
		     "Do you want to retry retrieval?") ||
	    !t_fail ("bad repository signature, known key",
		     "Signature verification failed for file 'repomd.xml' from repository 'Example'.\n", "", 4, FALSE,
		     PK_ERROR_ENUM_GPG_FAILURE,
		     T_C T23_BODY " Details: Signature verification failed for file 'repomd.xml' from repository 'Example'.") ||
	    !t_fail ("key not trusted",
		     "Signature verification failed [3-Signature is OK, but key is not trusted]\n", tu_end, 1, TRUE,
		     PK_ERROR_ENUM_GPG_FAILURE, T_U T11_BODY))
		return FALSE;
	/* Bidi controls could reorder a key name or log line. */
	shown = atropos_display_text ("a\u202eb\u2066c\u2028d\u200fe\u061cf", 0);
	if (g_strcmp0 (shown, "a b c d e f") != 0) {
		g_printerr ("fixes: bidi controls kept: %s\n", shown);
		return FALSE;
	}
	g_free (shown);
	/* The guard stops where /dev/null is not a device. */
	if (!test_is_device ("/dev/null") || test_is_device ("/dev") || test_is_device ("/dev/null/x") ||
	    test_is_device ("/nonexistent-atropos-pk-test")) {
		g_printerr ("fixes: the device check is wrong\n");
		return FALSE;
	}
	/* The check's two other failures get the C lead and T7, not raw text. */
	if (test_root_new () == NULL || !tc_standins () ||
	    !test_write ("/usr/bin/zypper.xml", "<?xml version='1.0'?>\n<stream>\n"
			 "<message type=\"error\">Unexpected answer from the update server.</message>\n"
			 "</stream>\n", 0644)) {
		g_printerr ("fixes: no stand-ins\n");
		return FALSE;
	}
	tc_get_updates ();
	if (test_error_code != PK_ERROR_ENUM_TRANSACTION_ERROR ||
	    g_strcmp0 (test_error_text, T_C T7_BODY "Unexpected answer from the update server.") != 0) {
		g_printerr ("fixes: exit 0 with an error message sent %s: %s\n",
			    pk_error_enum_to_string (test_error_code), test_error_text);
		return FALSE;
	}
	test_write ("/usr/bin/zypper.xml", "<?xml version='1.0'?>\n<stream>\n<message type=\"error\">cut off", 0644);
	tc_get_updates ();
	if (test_error_code != PK_ERROR_ENUM_INTERNAL_ERROR || test_error_text == NULL ||
	    !g_str_has_prefix (test_error_text, T_C T7_BODY)) {
		g_printerr ("fixes: broken XML sent %s: %s\n", pk_error_enum_to_string (test_error_code), test_error_text);
		return FALSE;
	}
	test_root_free ();
	test_reset ();
	if (!fixes_digest_prompt () || !fixes_signatures ())
		return FALSE;
	/* Every test function leaves the guard's bus address behind. */
	{
		gchar *bus = g_strdup_printf ("unix:path=%s/bus", ATROPOS_TEST_NO_ROOT);
		gboolean same = g_strcmp0 (g_getenv ("DBUS_SYSTEM_BUS_ADDRESS"), bus) == 0 &&
			g_strcmp0 (g_getenv ("DBUS_SESSION_BUS_ADDRESS"), bus) == 0;

		g_free (bus);
		if (!same) {
			g_printerr ("fixes: a test left the system bus at %s\n", g_getenv ("DBUS_SYSTEM_BUS_ADDRESS"));
			return FALSE;
		}
	}
	return TRUE;
}

/*
 * Free space: the free-space seam and its limits, space_check before
 * transactional-update; and the agreed texts (T24, the details link and
 * the vendor words), compared whole.
 */
#define NEXT_CHECK(cond, ...) G_STMT_START { \
	if (!(cond)) { \
		g_printerr ("next: " __VA_ARGS__); \
		g_printerr ("\n"); \
		return FALSE; \
	} } G_STMT_END
#define T24_EXAMPLE "The update was not installed, and nothing on this computer was changed. " \
	"There is not enough free space on the disk for this update. Free up at " \
	"least 2.2 GiB, for example by emptying the Trash, deleting large files " \
	"you no longer need or removing apps you no longer use, then try again. " \
	"Details: the update needs about 3.3 GiB, and the disk has 1.1 GiB free • " \
	"the EFI system partition needs 32.0 MiB free and has 20.0 MiB free."
#define T24_BOOT_EXAMPLE "The update was not installed, and nothing on this computer was changed. " \
	"The small part of the disk that the computer starts from is too full for " \
	"the new start-up files in this update. Emptying the Trash or removing " \
	"apps does not free space there. Copy this text and report it to AtropOS. " \
	"Details: the EFI system partition needs 32.0 MiB free and has 20.0 MiB " \
	"free."
static gboolean
test_next (void)
{
	static const AtroposTestFree free_list[] = {
		{ "/", 5, 50 }, { "/boot", 7, 70 }, { NULL, 0, 0 },
	};
	guint64 avail = 0;
	guint64 total = 0;
	gchar *calls;

	/* The seam: no list answers nothing, and nothing is read from a real file system. */
	test_reset ();
	atropos_test_free = NULL;
	atropos_test_free_calls = 0;
	NEXT_CHECK (!atropos_fs_space ("/", &avail, &total) && avail == 0 && total == 0 &&
		    atropos_test_free_calls == 1, "the seam answered without a list");
	atropos_test_free = free_list;
	NEXT_CHECK (atropos_fs_space ("/", &avail, &total) && avail == 5 && total == 50, "root: %" G_GUINT64_FORMAT, avail);
	NEXT_CHECK (atropos_fs_space ("/boot", &avail, &total) && avail == 7 && total == 70, "ESP: %" G_GUINT64_FORMAT, avail);
	NEXT_CHECK (!atropos_fs_space ("/efi", &avail, &total) && !atropos_fs_space (NULL, &avail, &total),
		    "a path not in the list was answered");
	atropos_test_free = NULL;
	NEXT_CHECK (ATROPOS_SPACE_MARGIN_BYTES == (guint64) (guint64) 1024 * 1024 * 1024 && ATROPOS_ESP_MIN_BYTES == (guint64) (guint64) 32 * 1024 * 1024,
		    "the free-space limits changed");

	/* mountinfo is a fixed path, so the test build reads it below the test root. */
	NEXT_CHECK (runner_root (), "no test root");
	NEXT_CHECK (g_str_has_prefix (atropos_path (ATROPOS_MOUNTINFO), atropos_test_root) &&
		    test_write (ATROPOS_MOUNTINFO, "stand-in\n", 0644), "mountinfo is not below the test root");

	/* space_check refuses before transactional-update starts. */
	NEXT_CHECK (runner_tu ("echo 'New default snapshot is #32 (/.snapshots/32/snapshot).'\nexit 0\n"),
		    "no transactional-update stand-in");
	atropos_test_space_refuse = TRUE;
	runner_update (0);
	atropos_test_space_refuse = FALSE;
	calls = runner_read ("/tu-calls");
	NEXT_CHECK (calls == NULL, "transactional-update ran after the space refusal: %s", calls);
	NEXT_CHECK (test_error_code == PK_ERROR_ENUM_NO_SPACE_ON_DEVICE && test_error_calls == 1 &&
		    test_finished == 1 && g_strcmp0 (test_error_text, T24_EXAMPLE) == 0,
		    "the refusal: code %d, %u errors, %u finished, %s", test_error_code, test_error_calls,
		    test_finished, test_error_text);
	/* Without the refusal the update runs as before. */
	test_reset ();
	runner_update (0);
	calls = runner_read ("/tu-calls");
	NEXT_CHECK (calls != NULL && test_error_calls == 0 && test_finished == 1,
		    "the update did not run: %s", test_error_text);
	g_free (calls);

	/* The agreed words, whole. */
	{
		gchar *boot = g_strdup_printf (LEAD_UPDATE " " BODY_SPACE_BOOT " Details: " ESP_DETAILS ".",
					       "32.0 MiB", "20.0 MiB");

		NEXT_CHECK (g_strcmp0 (boot, T24_BOOT_EXAMPLE) == 0, "T24 for the ESP: %s", boot);
		g_free (boot);
	}
	NEXT_CHECK (g_strcmp0 (ATROPOS_DETAILS_URL, "https://github.com/ahjolinna/AtropOS-Linux") == 0 &&
		    g_strcmp0 (ATROPOS_VENDOR_HEAD, "Now from another publisher") == 0, "the details link or the vendor words changed");

	test_root_free ();
	test_reset ();
	return test_buses_reset ();
}

int
main (void)
{
	const gchar *xml =
		"<?xml version='1.0'?>\n"
		"<stream>\n"
		"<message type=\"error\">solver broke</message>\n"
		"<install-summary download-size=\"18651390\" packages-to-change=\"2\">\n"
		"<to-upgrade>\n"
		"<solvable type=\"package\" name=\"bash\" edition=\"5.2-1.1\" arch=\"x86_64\" repository=\"repo-oss\" summary=\"The shell\"/>\n"
		"<solvable type=\"pattern\" name=\"base\" edition=\"1\" arch=\"x86_64\" repository=\"repo-oss\" summary=\"skip me\"/>\n"
		"</to-upgrade>\n"
		"<to-remove>\n"
		"<solvable type=\"package\" name=\"oldpkg\" edition=\"1-1\" arch=\"noarch\" repository=\"repo-oss\" summary=\"Gone\"/>\n"
		"</to-remove>\n"
		"</install-summary>\n"
		"</stream>\n";
	gchar *error_text = NULL;
	guint64 download_size = 1;
	GPtrArray *pkgs;

	/* First: no test may start a real program or reach a real bus. */
	if (!test_guard ())
		return 1;
	/* A failed test returns early: its test root must not stay in TMPDIR. */
	atexit (test_root_free);
	/* ATROPOS_PK_TEST_FAIL_WITH_ROOT: fail with a test root made, to check the cleanup. */
	if (g_getenv ("ATROPOS_PK_TEST_FAIL_WITH_ROOT") != NULL) {
		test_root_new ();
		return 1;
	}
	/*
	 * A GLib critical is a bug: g_strndup with a negative length only warns
	 * and returns NULL, so a test that checks the text alone would pass.
	 */
	g_log_set_always_fatal (G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	pkgs = parse_zypper_xml (xml, &error_text, &download_size);

	if (pkgs == NULL || pkgs->len != 2 || download_size != 18651390) {
		g_printerr ("expected 2 packages, error=%s\n", error_text != NULL ? error_text : "none");
		return 1;
	}
	if (error_text != NULL) {
		g_printerr ("unexpected error with packages present: %s\n", error_text);
		return 1;
	}
	g_ptr_array_free (pkgs, TRUE);

	{
		gchar *blank = atropos_error_text ("", 4);
		gchar *spaces = atropos_error_text (" \n\t", 9);
		gchar *unknown = atropos_error_text (NULL, -1);
		gchar *kept = atropos_error_text ("mirror down", 4);

		if (g_strcmp0 (blank, "The updater stopped with no output (code 4). Nothing was changed. "
			       "Try again later. If it happens again, report it to AtropOS.") != 0 ||
		    strstr (spaces, "no output (code 9).") == NULL ||
		    g_strcmp0 (unknown, "The updater stopped with no output. Nothing was changed. "
			       "Try again later. If it happens again, report it to AtropOS.") != 0 ||
		    strcmp (kept, "mirror down") != 0) {
			g_printerr ("blank error text mapping failed: %s\n", blank);
			return 1;
		}
		g_free (blank);
		g_free (spaces);
		g_free (unknown);
		g_free (kept);
	}
	{
		const gchar *log =
			"Preloading: zsh-autosuggestions-0.7.1-1.1.noarch.rpm "
			"[Error: \"The requested URL returned error: 404\", trying next mirror.]\n"
			"Preloading: zsh-autosuggestions-0.7.1-1.1.noarch.rpm [done]\n"
			"Preloading: patterns-atropos-base-0.4.0-23.1.x86_64.rpm "
			"[The requested URL returned error: 404]\n"
			"Preloading: zsh-completions-0.36.0-1.1.noarch.rpm "
			"[The requested URL returned error: 404]\n"
			"ERROR: zypper failed with exit code 4!\n"
			"Use '--interactive' for manual problem resolution.\n"
			"Removing snapshot #5...\n";
		gchar *missing = t_missing (log);

		if (g_strcmp0 (missing, T_U T1_BODY "not on the server yet: "
			       "patterns-atropos-base-0.4.0-23.1.x86_64.rpm and "
			       "zsh-completions-0.36.0-1.1.noarch.rpm.") != 0) {
			g_printerr ("404 error text mapping failed: %s\n",
				    missing != NULL ? missing : "none");
			return 1;
		}
		if (zypper_error_code (4, log) != PK_ERROR_ENUM_PACKAGE_DOWNLOAD_FAILED) {
			g_printerr ("404 exit code mapping failed\n");
			return 1;
		}
		g_free (missing);
		if (t_missing ("mirror down\n") != NULL) {
			g_printerr ("404 error text matched a normal failure\n");
			return 1;
		}
	}
	{
		const gchar *log =
			"In cache libavutil60-8.1.2-5.1.2.1.sr20261001.x86_64.rpm (16/32), 377.6 KiB\n"
			"In cache libcjson1-1.7.19-3.1.2.1.sr20261001.x86_64.rpm (17/32),  41.3 KiB\n"
			"Verifying [....done]\n"
			"Preparing [...done]\n"
			"Problem occurred during or after installation or removal of packages:\n"
			"Executing the transaction failed because of the following problems:\n"
			"    file /etc/sudoers.d from install of atychia-0.19-9.1.x86_64 "
			"conflicts with file from package sudo-1.9.17p2-4.1.x86_64\n"
			"Please see the above error message for a hint.\n"
			"Application returned with exit status 8.\n"
			"ERROR: zypper dup on /.snapshots/3/snapshot failed with exit code 8!\n"
			"Found plugin \"/usr/lib/tukit/plugins/10-sdbootutil.tukit\"\n"
			"Discarding snapshot 3.\n"
			"transactional-update finished\n";
		gchar *shown = friendly_failure_text (log, 1);
		gchar *status_only;
		gchar *noise;
		const gchar *cache_only =
			"In cache foo.rpm (1/1), 1 KiB\n"
			"Discarding snapshot 3.\n"
			"transactional-update finished\n";
		const gchar *dep =
			"Computing distribution upgrade...\n"
			"Problem: the to be installed atychia-0.19-12.1.x86_64 requires "
			"libfoo.so.1()(64bit), but this requirement cannot be provided\n"
			"  not installable providers: libfoo.so.1()(64bit)\n"
			" Solution 1: do not install atychia-0.19-12.1.x86_64\n"
			" Solution 2: break atychia-0.19-12.1.x86_64 by ignoring some of its dependencies\n"
			"Choose from above solutions by number or cancel [1/2/c/d/?] (c): c\n"
			"ERROR: zypper dup on /.snapshots/7/snapshot failed with exit code 4!\n"
			"Discarding snapshot 7.\n";

		if (g_strcmp0 (shown, T_U T3_BODY " Details: /etc/sudoers.d is in both "
			       "atychia-0.19-9.1.x86_64 and sudo-1.9.17p2-4.1.x86_64.") != 0) {
			g_printerr ("conflict error text mapping failed: %s\n",
				    shown != NULL ? shown : "none");
			g_free (shown);
			return 1;
		}
		g_free (shown);
		if (zypper_error_code (8, log) != PK_ERROR_ENUM_PACKAGE_CONFLICTS ||
		    zypper_error_code (1, log) != PK_ERROR_ENUM_PACKAGE_CONFLICTS) {
			g_printerr ("conflict exit code mapping failed\n");
			return 1;
		}
		/* A short failure gets the head too. */
		shown = friendly_failure_text ("mirror down\n", 4);
		if (g_strcmp0 (shown, T_U T7_BODY "mirror down") != 0) {
			g_printerr ("short error was passed through raw: %s\n", shown);
			return 1;
		}
		g_free (shown);
		noise = friendly_failure_text (cache_only, 1);
		if (g_strcmp0 (noise, T_U T8_BODY " Details: error code 1.") != 0) {
			g_printerr ("noise-only error text mapping failed: %s\n",
				    noise != NULL ? noise : "none");
			g_free (noise);
			return 1;
		}
		g_free (noise);
		status_only = friendly_failure_text (
			"In cache foo.rpm (1/1), 1 KiB\n"
			"Application returned with exit status 8.\n"
			"Discarding snapshot 3.\n", 1);
		if (g_strcmp0 (status_only, T_U T8_BODY " Details: error code 8.") != 0) {
			g_printerr ("exit-status fallback failed: %s\n",
				    status_only != NULL ? status_only : "none");
			g_free (status_only);
			return 1;
		}
		g_free (status_only);
		shown = friendly_failure_text (dep, 1);
		if (g_strcmp0 (shown, T_U T6_BODY "atychia needs libfoo.so.1()(64bit), which is not available") != 0) {
			g_printerr ("dependency error text mapping failed: %s\n",
				    shown != NULL ? shown : "none");
			g_free (shown);
			return 1;
		}
		g_free (shown);
		if (zypper_error_code (1, dep) != PK_ERROR_ENUM_DEP_RESOLUTION_FAILED) {
			g_printerr ("dependency exit code mapping failed\n");
			return 1;
		}
		shown = friendly_failure_text (
			"In cache foo.rpm (1/1), 1 KiB\n"
			"ERROR: snapper create failed: no space in metadata\n"
			"Discarding snapshot 9.\n", 1);
		if (g_strcmp0 (shown, T_U T7_BODY "ERROR: snapper create failed: no space in metadata") != 0) {
			g_printerr ("ERROR line was dropped: %s\n",
				    shown != NULL ? shown : "none");
			g_free (shown);
			return 1;
		}
		g_free (shown);
		if (zypper_error_code (4, "mirror down") != PK_ERROR_ENUM_TRANSACTION_ERROR) {
			g_printerr ("generic exit 4 was reported as a dependency error\n");
			return 1;
		}
	}
	{
		/* The 2026-11-05 Discover failure, from transactional-update.log. */
		const gchar *log =
			"transactional-update 6.1.3 started\n"
			"Separate /var detected.\n"
			"Using snapshot 6 as base for new snapshot 7.\n"
			"ID: 7\n"
			"Calling zypper --gpg-auto-import-keys --no-cd dup\n"
			"Executing `zypper -R /tmp/transactional-update-pyoXnO --gpg-auto-import-keys --no-cd dup -y --auto-agree-with-product-licenses`:\n"
			"Refreshing service 'openSUSE'.\n"
			"Loading repository data...\n"
			"Reading installed packages...\n"
			"Computing distribution upgrade...\n"
			"The following 8 packages are going to be upgraded:\n"
			"curl libcurl4 libheif1 libimobiledevice-1_0-6 libjpeg8 libnfs16 nvidia-open-driver-G07-signed-kmp-longterm nvidia-open-driver-G07-signed-kmp-meta\n"
			"8 packages to upgrade, 3 new.\n"
			"Package download size:   234.5 MiB\n"
			"Continue? [y/n/v/...? shows all options] (y): y\n"
			"Do you agree with the terms of the license? [yes/no] (no): no\n"
			"Aborting installation due to the need for license confirmation.\n"
			"Please restart the operation in interactive mode and confirm your agreement with required licenses, or use the --auto-agree-with-licenses option.\n"
			"Application returned with exit status 4.\n"
			"ERROR: zypper --gpg-auto-import-keys --no-cd dup on /.snapshots/7/snapshot failed with exit code 4!\n"
			"Use '--interactive' for manual problem resolution.\n"
			"Removing snapshot #7...\n"
			"Discarding snapshot 7.\n"
			"transactional-update finished\n";
		gchar *shown = friendly_failure_text (log, 1);
		gchar *tail;
		GString *long_log = g_string_new (NULL);
		guint k;

		if (g_strcmp0 (shown, T_U T2_BODY) != 0 ||
		    zypper_error_code (1, log) != PK_ERROR_ENUM_NO_LICENSE_AGREEMENT ||
		    !t_fail ("11-05 licence, update", log, "", 1, TRUE, PK_ERROR_ENUM_PACKAGE_INSTALL_BLOCKED,
			     T_U T2_BODY) ||
		    !t_fail ("11-05 licence, check", log, "", 4, FALSE, PK_ERROR_ENUM_NO_LICENSE_AGREEMENT,
			     T_C T2_BODY)) {
			g_printerr ("license abort mapping failed: %s\n", shown != NULL ? shown : "none");
			g_free (shown);
			return 1;
		}
		g_free (shown);
		for (k = 0; k < 20; k++)
			g_string_append_printf (long_log, "package line %u\n", k);
		g_string_append (long_log, "ERROR: snapper close failed: the real reason\n"
					   "Discarding snapshot 7.\n");
		tail = t_plain (long_log->str);
		if (g_strcmp0 (tail, T_U T7_BODY "package line 16 \u2022 package line 17 \u2022 "
			       "package line 18 \u2022 package line 19 \u2022 "
			       "ERROR: snapper close failed: the real reason") != 0) {
			g_printerr ("tail selection failed: %s\n", tail != NULL ? tail : "none");
			g_free (tail);
			g_string_free (long_log, TRUE);
			return 1;
		}
		g_free (tail);
		g_string_free (long_log, TRUE);
	}
	{
		/*
		 * The 2026-11-21 update from transactional-update.log, four
		 * packages instead of 292. The row and Discover's bar move
		 * from the start, never go back, and Cancel stops once zypper
		 * returns.
		 */
		const gchar *steps[] = {
			"transactional-update 6.1.3 started\n"
			"Separate /var detected.\n"
			"Using snapshot 18 as base for new snapshot 19.\n",
			"ID: 19\n"
			"Transaction completed.\n",
			"Executing `zypper -R /tmp/transactional-update-qWmvjv --gpg-auto-import-keys --no-cd dup -y --auto-agree-with-product-licenses`:\n"
			"Refreshing service 'openSUSE'.\n"
			"Retrieving repository 'update-slowroll' metadata [.done]\n"
			"Loading repository data...\n"
			"Reading installed packages...\n",
			"Computing distribution upgrade...\n"
			"The following 4 packages are going to be upgraded:\n"
			"breeze6-cursors glibc kwayland6 plasma6-workspace-wallpapers\n"
			"4 packages to upgrade.\n"
			"Package download size:   596.5 MiB\n"
			"Continue? [y/n/v/...? shows all options] (y): y\n",
			"Preloading Packages [..\n"
			"Preloading: glibc-2.44-4.1.x86_64.rpm [done]\n"
			".\n"
			"Preloading: kwayland6-6.8.3-1.x86_64.rpm [Error: \"The requested URL returned error: 404\", trying next mirror.]\n",
			"Preloading: kwayland6-6.8.3-1.x86_64.rpm [done]\n",
			"Preloading: breeze6-cursors-6.8.3-1.1.noarch.rpm [done]\n"
			"Preloading: plasma6-workspace-wallpapers-6.8.3-1.1.noarch.rpm [done]\n"
			".done]\n",
			"Retrieving: breeze6-cursors-6.8.3-1.1.noarch (update-slowroll) (1/4),   1.4 MiB\n"
			"Retrieving: glibc-2.44-4.1.x86_64 (update-slowroll) (2/4),   2.2 MiB\n"
			"Retrieving: kwayland6-6.8.3-1.x86_64 (update-slowroll) (3/4),  23.9 KiB\n"
			"Retrieving: plasma6-workspace-wallpapers-6.8.3-1.1.noarch (update-slowroll) (4/4), 294.0 MiB\n"
			"Verifying [...........done]\n"
			"Preparing [...done]\n",
			"(  1/4) Installing: glibc-2.44-4.1.x86_64 [..done]\n"
			"(  1/4) Executing postin script for: glibc-2.44-4.1.x86_64 [..done]\n",
			"(  2/4) Installing: kwayland6-6.8.3-1.x86_64 [..done]\n"
			"(  3/4) Installing: breeze6-cursors-6.8.3-1.1.noarch [..done]\n"
			"(  4/4) Installing: plasma6-workspace-wallpapers-6.8.3-1.1.noarch [..done]\n"
			"(4/4) Cleaning up: glibc-2.43-1.1.x86_64 [..done]\n",
			"Application returned with exit status 0.\n"
			"Executing `zypper -R /tmp/transactional-update-gRIlRC -n purge-kernels`:\n"
			"Reading installed packages...\n"
			"Application returned with exit status 0.\n",
			"New default snapshot is #19 (/.snapshots/19/snapshot).\n"
			"transactional-update finished\n",
		};
		/* The row at the start and after each step. Preloading counts 1, 2 then 4 of 4. */
		const guint row[] = { 1, 1, 3, 6, 10, 20, 30, 50, 50, 61, 95, 96, 100 };
		AtroposRun run;
		GString *line = g_string_new (NULL);
		guint i;

		memset (&run, 0, sizeof run);
		run.item_id = "System updates;pending;noarch;slowroll";
		test_status = PK_STATUS_ENUM_SETUP;
		test_percentage = ATROPOS_PERCENTAGE_INVALID;
		advance (NULL, &run, 1);
		for (i = 0; i < G_N_ELEMENTS (steps); i++) {
			guint expected_row = row[i + 1];

			note_output (NULL, &run, line, steps[i], FALSE);
			if (test_item != expected_row || test_percentage_refused != 0 || test_discover_drops != 0) {
				g_printerr ("update progress step %u: row %u, expected %u; refused %u; drops %u\n",
					    i, test_item, expected_row, test_percentage_refused, test_discover_drops);
				return 1;
			}
			/* Discover ignores the percentage while preparing, then shows 10. */
			if (i == 2 && test_discover != -1) {
				g_printerr ("bar moved while preparing: %d\n", test_discover);
				return 1;
			}
			if (i == 3 && (test_status != PK_STATUS_ENUM_DOWNLOAD || test_discover != 10 ||
				       run.expected != 4 || test_item_status != PK_STATUS_ENUM_DOWNLOAD)) {
				g_printerr ("download start: status %d, bar %d, expected %u\n",
					    test_status, test_discover, run.expected);
				return 1;
			}
			if (i == 8 && (test_status != PK_STATUS_ENUM_UPDATE || test_discover != 61 ||
				       test_item_status != PK_STATUS_ENUM_UPDATE || !test_allow_cancel)) {
				g_printerr ("install step: status %d, bar %d, cancel %d\n",
					    test_status, test_discover, test_allow_cancel);
				return 1;
			}
		}
		if (test_allow_cancel || !run.committed || run.phase != ATROPOS_PHASE_CLOSE ||
		    test_status != PK_STATUS_ENUM_COMMIT || test_discover != 95 || test_percentage != 100) {
			g_printerr ("close step: cancel %d, committed %d, status %d, bar %d, percentage %u\n",
				    test_allow_cancel, run.committed, test_status, test_discover, test_percentage);
			return 1;
		}
		g_string_free (line, TRUE);
	}
	{
		/* zypper's summary line, in each form transactional-update.log has. */
		guint n = 0;

		if (!summary_downloads ("745 packages to upgrade, 14 to downgrade, 25 new, 1 to remove.", &n) || n != 784 ||
		    !summary_downloads ("5 packages to upgrade, 5 to downgrade, 5  to change vendor.", &n) || n != 10 ||
		    !summary_downloads ("3 packages to remove.", &n) || n != 0 ||
		    !summary_downloads ("1 new package to install.", &n) || n != 1 ||
		    summary_downloads ("1 Problem:", &n) ||
		    summary_downloads ("6.18.63-1-longterm.", &n) ||
		    summary_downloads ("2 packages are broken.", &n)) {
			g_printerr ("summary parse failed: %u\n", n);
			return 1;
		}
	}
	{
		/* A check has no row, so its output sends no progress. */
		AtroposRun run;
		GString *line = g_string_new (NULL);
		guint calls = test_item_calls;

		memset (&run, 0, sizeof run);
		note_output (NULL, &run, line, "Retrieving: a (repo-oss) (1/2), 1 KiB\n( 1/2) Installing: a [..done]\n"
			     "Application returned with exit status 0.\n", TRUE);
		if (test_item_calls != calls || run.committed) {
			g_printerr ("a check sent update progress\n");
			return 1;
		}
		g_string_free (line, TRUE);
	}
	{
		/* A missing repomd.xml is a repository problem, not an unpublished package. */
		const gchar *repo = "File './repodata/repomd.xml' not found on medium 'http://download.opensuse.org/slowroll/repo/oss/'\n";
		gchar *reason = t_last_reason ("Retrieving repository 'x' metadata [error]\n"
						  "Repository 'x' is invalid.\n"
						  "Use '--interactive' for manual problem resolution.\n");

		if (zypper_error_code (4, repo) != PK_ERROR_ENUM_REPO_NOT_AVAILABLE ||
		    t_missing (repo) != NULL ||
		    g_strcmp0 (reason, "Repository 'x' is invalid.") != 0) {
			g_printerr ("repository failure mapping failed: %s\n", reason != NULL ? reason : "none");
			g_free (reason);
			return 1;
		}
		g_free (reason);
	}
	{
		/* A check without a network says so in one sentence. */
		AtroposRun run;

		memset (&run, 0, sizeof run);
		run.exit_code = 4;
		run.stderr_text = g_strdup ("Retrieving repository 'repo-oss' metadata [error]\n"
					    "Download (curl) error for 'http://download.opensuse.org/slowroll/repo/oss/repodata/repomd.xml':\n"
					    "Error code: Connection failed\n"
					    "Error message: Could not resolve host: download.opensuse.org\n");
		test_online = FALSE;
		fail_check (NULL, NULL, &run);
		if (test_error_code != PK_ERROR_ENUM_NO_NETWORK ||
		    g_strcmp0 (test_error_text, "Could not check for updates because this computer is not "
			       "connected to the internet. Connect to a network and check again.") != 0) {
			g_printerr ("offline check failed: %s\n", test_error_text);
			return 1;
		}
		test_online = TRUE;
		fail_check (NULL, NULL, &run);
		if (test_error_code != PK_ERROR_ENUM_REPO_NOT_AVAILABLE ||
		    g_strcmp0 (test_error_text, "Could not check for updates because the update servers "
			       "could not be reached. This is usually temporary. Try again in a few "
			       "minutes. Details: Error message: Could not resolve host: "
			       "download.opensuse.org") != 0) {
			g_printerr ("unreachable server check failed: %s\n", test_error_text);
			return 1;
		}
		atropos_run_clear (&run);
	}
	if (zypper_error_code (7, NULL) != PK_ERROR_ENUM_CANNOT_GET_LOCK ||
	    zypper_error_code (106, NULL) != PK_ERROR_ENUM_REPO_NOT_AVAILABLE ||
	    zypper_error_code (4, "Timeout exceeded when accessing the mirror") != PK_ERROR_ENUM_REPO_NOT_AVAILABLE ||
	    zypper_error_code (8, "the following conflict was found") != PK_ERROR_ENUM_PACKAGE_CONFLICTS ||
	    zypper_error_code (5, NULL) != PK_ERROR_ENUM_NOT_AUTHORIZED ||
	    zypper_error_code (1, NULL) != PK_ERROR_ENUM_INTERNAL_ERROR ||
	    zypper_error_code (6, NULL) != PK_ERROR_ENUM_REPO_CONFIGURATION_ERROR ||
	    zypper_error_code (105, NULL) != PK_ERROR_ENUM_TRANSACTION_CANCELLED ||
	    zypper_error_code (137, NULL) != PK_ERROR_ENUM_PROCESS_KILL ||
	    zypper_error_code (1, "No space left on device") != PK_ERROR_ENUM_NO_SPACE_ON_DEVICE) {
		g_printerr ("exit code mapping failed\n");
		return 1;
	}
	{
		GHashTable *table = parse_rpm_qa ("bash\t5.2-1.1\tx86_64\tThe shell\n"
						  "bash\t5.2-1.1\ti586\tThe shell 32\n"
						  "\n"
						  "broken-line\n"
						  "onlyname\tone\n");
		GSList *hits = g_hash_table_lookup (table, "bash");
		PkBitfield installed_only = pk_bitfield_value (PK_FILTER_ENUM_INSTALLED);
		PkBitfield available_only = pk_bitfield_value (PK_FILTER_ENUM_NOT_INSTALLED);

		if (hits == NULL || g_slist_length (hits) != 2 ||
		    g_hash_table_lookup (table, "onlyname") != NULL ||
		    g_hash_table_lookup (table, "broken-line") != NULL) {
			g_printerr ("rpm parse failed\n");
			return 1;
		}
		if (!installed_has_edition (hits, "5.2-1.1", "x86_64") ||
		    installed_has_edition (hits, "5.2-1.1", "noarch")) {
			g_printerr ("edition match failed\n");
			return 1;
		}
		g_hash_table_destroy (table);
		if (!resolve_wants_installed (0) || !resolve_wants_available (0) ||
		    !resolve_wants_installed (installed_only) ||
		    resolve_wants_available (installed_only) ||
		    resolve_wants_installed (available_only) ||
		    !resolve_wants_available (available_only)) {
			g_printerr ("filter match failed\n");
			return 1;
		}
		{
			gchar *plain = resolve_name ("bash");
			if (g_strcmp0 (plain, "bash") != 0) {
				g_printerr ("plain name failed\n");
				g_free (plain);
				return 1;
			}
			g_free (plain);
		}
		{
			gchar *from_id = resolve_name ("bash;5.2-1.1;x86_64;installed");
			if (g_strcmp0 (from_id, "bash") != 0) {
				g_printerr ("package-id name failed\n");
				g_free (from_id);
				return 1;
			}
			g_free (from_id);
		}
	}
	if (g_strcmp0 (ATROPOS_NOTIFY_TITLE, "System updates ready") != 0 ||
	    g_strcmp0 (ATROPOS_NOTIFY_BODY, "The updates take effect when you restart the computer. "
		       "You can keep working until then.") != 0 ||
	    g_strcmp0 (ATROPOS_NOTIFY_APP, "AtropOS") != 0 ||
	    g_strcmp0 (ATROPOS_NOTIFY_EXPIRE, "@i -1") != 0 ||
	    g_strcmp0 (ATROPOS_NOTIFY_REPLACES, "@u 0") != 0) {
		g_printerr ("notification body failed\n");
		return 1;
	}
	{
		/* A check's solver conflict, as zypper --xmlout prints it. */
		AtroposRun run = { 0 };
		gchar *raw;
		gchar *shown;

		run.output = (gchar *)
			"<?xml version='1.0'?>\n"
			"<stream>\n"
			"<message type=\"info\">Refreshing service &apos;openSUSE&apos;.</message>\n"
			"<message type=\"info\">Computing distribution upgrade...</message>\n"
			"<message type=\"info\">1 Problem:</message>\n"
			"<message type=\"info\">Problem: 1: the installed foo-1-1.x86_64 requires &apos;libbar.so.2&apos;, "
			"but this requirement cannot be provided</message>\n"
			"<prompt id=\"6\">\n"
			"<description>Problem: 1: the installed foo-1-1.x86_64 requires &apos;libbar.so.2&apos;, "
			"but this requirement cannot be provided\n"
			"Solution 1: deinstallation of foo-1-1.x86_64\n"
			"Solution 2: keep obsolete bar-2-1.x86_64</description>\n"
			"<text>Choose from above solutions by number or cancel</text>\n"
			"<option value=\"1\" desc=\"Choose solution 1\"/>\n"
			"<option default=\"1\" value=\"c\" desc=\"Choose no solution and cancel.\"/>\n"
			"</prompt>\n"
			"</stream>\n";
		run.exit_code = 4;
		raw = command_log (&run);
		shown = friendly_failure_text (raw, 4);
		if (g_strcmp0 (shown, T_U T6_BODY "foo needs libbar.so.2, which is not available") != 0 ||
		    !t_fail ("xml solver problem, check", run.output, "", 4, FALSE,
			     PK_ERROR_ENUM_DEP_RESOLUTION_FAILED,
			     T_C T6_BODY "foo needs libbar.so.2, which is not available")) {
			g_printerr ("xml solver problem failed: %s\n", shown != NULL ? shown : "(null)");
			return 1;
		}
		g_free (shown);
		g_free (raw);

		raw = xml_log_to_text ("plain &amp; text\n");
		if (g_strcmp0 (raw, "plain &amp; text\n") != 0) {
			g_printerr ("plain text was rewritten: %s\n", raw);
			return 1;
		}
		g_free (raw);
		raw = xml_log_to_text ("<stream><message>a &#233; &#x41;</message><message>b</message></stream>");
		if (g_strcmp0 (raw, "a \xc3\xa9 A\nb\n") != 0) {
			g_printerr ("xml entity or line split failed: %s\n", raw);
			return 1;
		}
		g_free (raw);
	}
	{
		/* A stalled check command stops at its limit and says why. */
		gchar *argv[] = { "/usr/bin/zypper", "refresh", NULL };
		AtroposRun run;
		gint64 started;
		gboolean ok;
		gint64 took;

		if (test_root_new () == NULL || !test_standin ("/usr/bin/zypper", "#!/bin/sh\nexec sleep 30\n")) {
			g_printerr ("check timeout: no stand-in\n");
			return 1;
		}
		started = g_get_monotonic_time ();
		ok = run_command (NULL, argv, &run, 1, NULL);
		took = g_get_monotonic_time () - started;
		test_root_free ();
		if (ok || !run.timed_out || run.cancelled || took > 15 * G_USEC_PER_SEC) {
			g_printerr ("check timeout failed: ok=%d timed_out=%d took=%lldms\n",
				    ok, run.timed_out, (long long) (took / 1000));
			return 1;
		}
		test_online = TRUE;
		fail_check (NULL, NULL, &run);
		if (test_error_code != PK_ERROR_ENUM_REPO_NOT_AVAILABLE ||
		    strstr (test_error_text, "did not answer in time") == NULL) {
			g_printerr ("check timeout text failed: %s\n", test_error_text);
			return 1;
		}
		atropos_run_clear (&run);
	}
	{
		/* The notification's account lookup copies out of its own buffer. */
		gchar *name = NULL;
		gchar *home = NULL;

		if (!lookup_user (0, &name, &home) || g_strcmp0 (name, "root") != 0 || home == NULL) {
			g_printerr ("lookup_user(0) failed: %s %s\n", name, home);
			return 1;
		}
		g_free (name);
		g_free (home);
		name = home = NULL;
		if (lookup_user ((uid_t) 4000000000u, &name, &home) || name != NULL || home != NULL) {
			g_printerr ("lookup_user found an unused uid\n");
			return 1;
		}
	}
	/* test_runner () leaves its own root's address; every function starts from the guard's. */
	if (!test_base () || !test_runner () || !test_buses_reset () || !test_check () || !test_texts () ||
	    !test_combine () || !test_fixes () || !test_next ())
		return 1;
	g_print ("parse ok\n");
	return 0;
}
#endif
