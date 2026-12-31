/* $OpenBSD$ */

/*
 * Copyright (c) 2026 Sam Dorey
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF MIND, USE, DATA OR PROFITS, WHETHER
 * IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING
 * OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/types.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "tmux.h"
#include "remote.h"

/*
 * Mount the sessions of a remote tmux as local sessions.
 *
 * Each remote session is driven by a "tmux -C" control client over SSH. Local
 * proxy panes have a pty but no process: their content is fed from the
 * remote's %output and keys are sent back with send-keys.
 *
 * Names and layouts come from the remote and are not trusted: they are never
 * made part of a local command or shell string, and remote objects are always
 * addressed by id.
 */

struct remote_hosts remote_hosts = TAILQ_HEAD_INITIALIZER(remote_hosts);

#define REMOTE_HISTORY 1000		/* lines of history to fetch per pane */
#define REMOTE_RETRY_MAX 30		/* seconds */
#define REMOTE_PASTE_MAX (256 * 1024)	/* bytes of pasted content */
#define REMOTE_PASTE_CHUNK 16000	/* source bytes per printf argument */

static void	remote_update_cb(struct job *);
static void	remote_complete_cb(struct job *);
static void	remote_free_cb(void *);
static void	remote_refresh_timer(int, short, void *);
static void	remote_retry_timer(int, short, void *);
static void	remote_schedule_refresh(struct remote_host *, u_int);
static void	remote_seed_pane(struct window_pane *);

void
remote_init(void)
{
	TAILQ_INIT(&remote_hosts);
}

static void
remote_free_tree(struct remote_sessions *tree)
{
	struct remote_session	*rs, *rs1;
	struct remote_window	*rw, *rw1;

	TAILQ_FOREACH_SAFE(rs, tree, entry, rs1) {
		TAILQ_FOREACH_SAFE(rw, &rs->windows, entry, rw1) {
			TAILQ_REMOVE(&rs->windows, rw, entry);
			free(rw->name);
			free(rw->layout);
			free(rw->visible);
			free(rw);
		}
		TAILQ_REMOVE(tree, rs, entry);
		free(rs->name);
		free(rs);
	}
}

struct remote_host *
remote_add(const char *name, const char *ssh_target, const char *tmux_target)
{
	struct remote_host	*rh;

	rh = xcalloc(1, sizeof *rh);
	rh->name = xstrdup(name);
	rh->ssh_target = xstrdup(ssh_target);
	if (tmux_target != NULL)
		rh->tmux_target = xstrdup(tmux_target);
	rh->state = REMOTE_DISCONNECTED;
	TAILQ_INIT(&rh->sessions);
	TAILQ_INIT(&rh->conns);
	evtimer_set(&rh->refresh_timer, remote_refresh_timer, rh);
	evtimer_set(&rh->retry_timer, remote_retry_timer, rh);
	TAILQ_INSERT_TAIL(&remote_hosts, rh, entry);
	return (rh);
}

struct remote_host *
remote_find(const char *name)
{
	struct remote_host	*rh;

	TAILQ_FOREACH(rh, &remote_hosts, entry) {
		if (strcmp(rh->name, name) == 0)
			return (rh);
	}
	return (NULL);
}

/* Destroy a local session, moving any clients elsewhere. */
static void
remote_destroy_session(struct session *s)
{
	log_debug("remote: destroying session %s", s->name);
	server_destroy_session(s);
	s->remote = NULL;
	session_destroy(s, 1, __func__);
}

/* Destroy everything local which belongs to a remote. */
static void
remote_destroy_sessions(struct remote_host *rh)
{
	struct session		*s, *s1;
	struct window		*w;
	struct window_pane	*wp;

	RB_FOREACH_SAFE(s, sessions, &sessions, s1) {
		if (s->remote == rh)
			remote_destroy_session(s);
	}

	/* Windows and panes may have been moved into other sessions. */
	do {
		RB_FOREACH(wp, window_pane_tree, &all_window_panes) {
			if (wp->remote != rh)
				continue;
			wp->remote = NULL;
			if (!TAILQ_EMPTY(&wp->window->winlinks)) {
				server_kill_pane(wp);
				break;
			}
		}
	} while (wp != NULL);
	RB_FOREACH(w, windows, &windows) {
		if (w->remote == rh)
			w->remote = NULL;
	}
}

static void
remote_conn_free(struct remote_conn *rc)
{
	/* job_free() invokes remote_free_cb(). */
	if (rc->job != NULL)
		job_free(rc->job);
	else
		remote_free_cb(rc);
}

static void
remote_disconnect(struct remote_host *rh)
{
	struct remote_conn	*rc, *rc1;

	evtimer_del(&rh->refresh_timer);
	evtimer_del(&rh->retry_timer);
	TAILQ_FOREACH_SAFE(rc, &rh->conns, entry, rc1)
		remote_conn_free(rc);
	rh->discovering = rh->rediscover = 0;
	rh->state = REMOTE_DISCONNECTED;
}

void
remote_remove(struct remote_host *rh)
{
	remote_disconnect(rh);
	remote_destroy_sessions(rh);
	remote_free_tree(&rh->sessions);
	TAILQ_REMOVE(&remote_hosts, rh, entry);
	free(rh->name);
	free(rh->ssh_target);
	free(rh->tmux_target);
	free(rh->error);
	free(rh);
}

/* Quote a string for sh(1). */
static char *
remote_shell_quote(const char *s)
{
	char	*out, *p;

	p = out = xmalloc(strlen(s) * 4 + 3);
	*p++ = '\'';
	for (; *s != '\0'; s++) {
		if (*s == '\'') {
			memcpy(p, "'\\''", 4);
			p += 4;
		} else
			*p++ = *s;
	}
	*p++ = '\'';
	*p = '\0';
	return (out);
}

/*
 * Path of the shared SSH connection. This lives next to the tmux socket, in a
 * directory only the user can write to. The name is hashed because the path
 * must be short enough for a socket and must not contain % for ssh.
 */
static char *
remote_control_path(struct remote_host *rh)
{
	char		*path, *copy;
	const u_char	*cp;
	u_int		 hash = 2166136261U;

	for (cp = (const u_char *)rh->name; *cp != '\0'; cp++)
		hash = (hash ^ *cp) * 16777619U;
	copy = xstrdup(socket_path);
	xasprintf(&path, "%s/remote-%08x", dirname(copy), hash);
	free(copy);
	return (path);
}

/* Show a message to every client looking at one of this remote's sessions. */
static void printflike(2, 3)
remote_message(struct remote_host *rh, const char *fmt, ...)
{
	struct client	*c;
	va_list		 ap;
	char		*s;

	va_start(ap, fmt);
	xvasprintf(&s, fmt, ap);
	va_end(ap);

	log_debug("remote: %s: %s", rh->name, s);
	TAILQ_FOREACH(c, &clients, entry) {
		if (c->session != NULL && c->session->remote == rh)
			status_message_set(c, 3000, 1, 0, 0, "%s: %s", rh->name,
			    s);
	}
	free(s);
}

/*
 * Show whether the sessions are live. While the link is down the status line
 * is red; @remote_state is also set so it may be used in formats.
 */
static void
remote_mark_sessions(struct remote_host *rh, int up)
{
	struct session		*s;
	struct options_entry	*o;

	RB_FOREACH(s, sessions, &sessions) {
		if (s->remote != rh)
			continue;
		options_set_string(s->options, "@remote_state", 0, "%s",
		    up ? "connected" : "disconnected");
		if (!up) {
			options_set_string(s->options, "status-style", 0,
			    "bg=red,fg=white");
		} else {
			o = options_get_only(s->options, "status-style");
			if (o != NULL)
				options_remove_or_default(o, -1, NULL);
		}
		server_redraw_session(s);
	}
}

/*
 * Open a window to authenticate interactively and set up the shared SSH
 * connection. It then runs remote-refresh to start the control connection.
 */
void
remote_connect(struct remote_host *rh, struct cmdq_item *item)
{
	struct client		*tc;
	struct spawn_context	 sc;
	char			*cause = NULL;
	char			*wname, *ctrl_path, *cmd, *qpath, *qtarget;
	char			*qname;

	if (rh->state == REMOTE_READY)
		return;
	if (rh->state == REMOTE_CONNECTING && !TAILQ_EMPTY(&rh->conns))
		return;
	if (rh->state == REMOTE_RETRYING) {
		rh->retries = 0;
		remote_connect_control(rh);
		return;
	}

	free(rh->error);
	rh->error = NULL;
	rh->state = REMOTE_CONNECTING;

	tc = cmdq_get_target_client(item);
	if (tc == NULL || tc->session == NULL) {
		remote_connect_control(rh);
		return;
	}

	ctrl_path = remote_control_path(rh);
	qpath = remote_shell_quote(ctrl_path);
	qtarget = remote_shell_quote(rh->ssh_target);
	qname = remote_shell_quote(rh->name);
	xasprintf(&cmd,
	    "P=%s; T=%s; N=%s; "
	    "ssh -o ControlPath=\"$P\" -O check \"$T\" 2>/dev/null && { "
	    "  tmux remote-refresh \"$N\"; exit 0; }; "
	    "ssh -o ControlPath=\"$P\" -O exit \"$T\" 2>/dev/null; "
	    "rm -f \"$P\"; "
	    "ssh -o ControlMaster=yes -o ControlPath=\"$P\" "
	    "-o ControlPersist=600 -o ServerAliveInterval=10 "
	    "-o ServerAliveCountMax=3 \"$T\" true && "
	    "tmux remote-refresh \"$N\" || { "
	    "  echo 'remote-add: auth failed. Press Enter to close.'; read x; }",
	    qpath, qtarget, qname);

	memset(&sc, 0, sizeof sc);
	sc.item = item;
	sc.s = tc->session;
	sc.tc = tc;
	sc.argc = 3;
	sc.argv = xcalloc(3, sizeof *sc.argv);
	sc.argv[0] = xstrdup("/bin/sh");
	sc.argv[1] = xstrdup("-c");
	sc.argv[2] = xstrdup(cmd);
	sc.environ = environ_create();
	xasprintf(&wname, "[auth:%s]", rh->name);
	sc.name = wname;
	sc.idx = -1;
	/* The active session may be remote but this must run locally. */
	sc.flags = SPAWN_NOTREMOTE;

	if (spawn_window(&sc, &cause) == NULL) {
		cmdq_error(item, "spawn auth window failed: %s", cause);
		free(cause);
		rh->state = REMOTE_FAILED;
		rh->error = xstrdup("failed to open auth window");
	}

	cmd_free_argv(sc.argc, sc.argv);
	environ_free(sc.environ);
	free(wname);
	free(ctrl_path);
	free(qpath);
	free(qtarget);
	free(qname);
	free(cmd);
}

/*
 * Start a control connection running the given command on the remote. All of a
 * host's connections share one SSH connection.
 */
static struct remote_conn *
remote_spawn_conn(struct remote_host *rh, const char *cmd, u_int session,
    int primary)
{
	struct remote_conn	*rc;
	char			*ctrl_path, *argv[20];
	int			 argc = 0;

	rc = xcalloc(1, sizeof *rc);
	rc->rh = rh;
	rc->session = session;
	rc->primary = primary;
	rc->state = REMOTE_CONNECTING;
	TAILQ_INIT(&rc->cmds);
	TAILQ_INSERT_TAIL(&rh->conns, rc, entry);

	/*
	 * There is no terminal to ask for a password on, so never try. The
	 * keepalives notice when the link has gone (sleep, network change).
	 */
	ctrl_path = remote_control_path(rh);
	argv[argc++] = xstrdup("ssh");
	argv[argc++] = xstrdup("-o");
	xasprintf(&argv[argc++], "ControlPath=%s", ctrl_path);
	argv[argc++] = xstrdup("-o");
	argv[argc++] = xstrdup("ControlMaster=auto");
	argv[argc++] = xstrdup("-o");
	argv[argc++] = xstrdup("ControlPersist=60");
	argv[argc++] = xstrdup("-o");
	argv[argc++] = xstrdup("BatchMode=yes");
	argv[argc++] = xstrdup("-o");
	argv[argc++] = xstrdup("ConnectTimeout=10");
	argv[argc++] = xstrdup("-o");
	argv[argc++] = xstrdup("ServerAliveInterval=10");
	argv[argc++] = xstrdup("-o");
	argv[argc++] = xstrdup("ServerAliveCountMax=3");
	argv[argc++] = xstrdup(rh->ssh_target);
	argv[argc++] = xstrdup(cmd);
	argv[argc] = NULL;
	free(ctrl_path);

	rc->job = job_run(NULL, argc, argv, NULL, NULL, NULL,
	    remote_update_cb, remote_complete_cb, remote_free_cb, rc,
	    JOB_NOWAIT|JOB_KEEPWRITE|JOB_SHOWSTDERR, -1, -1);
	while (argc > 0)
		free(argv[--argc]);
	if (rc->job == NULL) {
		remote_free_cb(rc);
		return (NULL);
	}
	return (rc);
}

/* Find the connection for a remote session. */
static struct remote_conn *
remote_find_conn(struct remote_host *rh, u_int session)
{
	struct remote_conn	*rc;

	TAILQ_FOREACH(rc, &rh->conns, entry) {
		if (rc->session == session)
			return (rc);
	}
	return (NULL);
}

static struct remote_conn *
remote_primary(struct remote_host *rh)
{
	struct remote_conn	*rc;

	TAILQ_FOREACH(rc, &rh->conns, entry) {
		if (rc->primary && rc->state == REMOTE_READY && rc->job != NULL)
			return (rc);
	}
	return (NULL);
}

/* The connection to use for a pane: its own session's if possible. */
static struct remote_conn *
remote_pane_conn(struct window_pane *wp)
{
	struct remote_host	*rh = wp->remote;
	struct remote_conn	*rc;

	if (rh == NULL || rh->state != REMOTE_READY)
		return (NULL);
	rc = remote_find_conn(rh, wp->window->remote_session);
	if (rc != NULL && rc->state == REMOTE_READY && rc->job != NULL)
		return (rc);
	return (remote_primary(rh));
}

/* Start the primary connection, which discovers the remote's sessions. */
void
remote_connect_control(struct remote_host *rh)
{
	struct remote_conn	*rc;
	char			*cmd, *q;

	if (rh->state == REMOTE_READY)
		return;
	TAILQ_FOREACH(rc, &rh->conns, entry) {
		if (rc->primary)
			return;
	}
	evtimer_del(&rh->retry_timer);
	if (rh->state != REMOTE_RETRYING)
		rh->state = REMOTE_CONNECTING;
	free(rh->error);
	rh->error = NULL;

	/*
	 * When first mounting, create a session if there isn't one. When
	 * reconnecting don't: if the sessions have gone, they have gone. Check
	 * first rather than create if attaching fails, because that also
	 * happens if the client is killed later.
	 */
	if (rh->mounted)
		cmd = xstrdup("tmux -C attach-session");
	else if (rh->tmux_target == NULL) {
		cmd = xstrdup("tmux has-session 2>/dev/null && "
		    "exec tmux -C attach-session || "
		    "exec tmux -C new-session");
	} else {
		q = remote_shell_quote(rh->tmux_target);
		xasprintf(&cmd, "tmux has-session -t %s 2>/dev/null && "
		    "exec tmux -C attach-session -t %s || "
		    "exec tmux -C new-session -s %s", q, q, q);
		free(q);
	}
	rc = remote_spawn_conn(rh, cmd, UINT_MAX, 1);
	free(cmd);
	if (rc == NULL) {
		rh->state = REMOTE_FAILED;
		rh->error = xstrdup("failed to run ssh");
	}
}

/*
 * Send a command to the remote. Every command must be a single one (no ';')
 * so that it produces exactly one reply block.
 */
static void printflike(4, 5)
remote_send(struct remote_conn *rc, enum remote_reply type, u_int id,
    const char *fmt, ...)
{
	struct bufferevent	*bev;
	struct remote_cmd	*rcmd;
	va_list			 ap;
	char			*s;

	if (rc->job == NULL || (bev = job_get_event(rc->job)) == NULL)
		return;

	va_start(ap, fmt);
	xvasprintf(&s, fmt, ap);
	va_end(ap);

	rcmd = xcalloc(1, sizeof *rcmd);
	rcmd->type = type;
	rcmd->id = id;
	TAILQ_INSERT_TAIL(&rc->cmds, rcmd, entry);

	bufferevent_write(bev, s, strlen(s));
	bufferevent_write(bev, "\n", 1);
	free(s);
}

/* Ask for the remote's sessions and windows. */
void
remote_refresh(struct remote_host *rh)
{
	struct remote_conn	*rc = remote_primary(rh);

	if (rc == NULL)
		return;
	if (rh->discovering) {
		rh->rediscover = 1;
		return;
	}
	rh->discovering = 1;
	remote_send(rc, REPLY_SESSIONS, 0,
	    "list-sessions -F '#{session_id}:#{session_name}'");
	remote_send(rc, REPLY_WINDOWS, 0, "list-windows -a -F '#{session_id}:"
	    "#{window_id}:#{window_active}:#{window_layout}:"
	    "#{window_visible_layout}:#{window_name}'");
}

static void
remote_refresh_timer(__unused int fd, __unused short events, void *arg)
{
	remote_refresh(arg);
}

/* Refresh soon, collapsing bursts of notifications into one. */
static void
remote_schedule_refresh(struct remote_host *rh, u_int ms)
{
	struct timeval	tv = { .tv_sec = ms / 1000,
			       .tv_usec = (ms % 1000) * 1000 };

	if (!evtimer_pending(&rh->refresh_timer, NULL))
		evtimer_add(&rh->refresh_timer, &tv);
}

static void
remote_retry_timer(__unused int fd, __unused short events, void *arg)
{
	remote_connect_control(arg);
}

static void
remote_update_error(struct remote_host *rh, const char *line)
{
	char	*s;

	utf8_stravis(&s, line, VIS_OCTAL|VIS_CSTYLE);
	s[strcspn(s, "\r")] = '\0';
	free(rh->error);
	rh->error = s;
}

/* The last connection has gone. Decide what to do about it. */
static void
remote_lost(struct remote_host *rh, struct remote_conn *rc, int status)
{
	struct timeval	 tv = { 0 };
	const char	*error = rh->error == NULL ? "" : rh->error;
	int		 connecting = (rc->state == REMOTE_CONNECTING);
	u_int		 delay;

	rh->discovering = rh->rediscover = 0;
	evtimer_del(&rh->refresh_timer);

	/* Never got as far as mounting anything. */
	if (!rh->mounted) {
		rh->state = REMOTE_FAILED;
		if (rh->error == NULL)
			xasprintf(&rh->error, "ssh exited with status %d",
			    WIFEXITED(status) ? WEXITSTATUS(status) : -1);
		return;
	}

	/* Reached the remote but there are no longer any sessions. */
	if (connecting && WIFEXITED(status) && WEXITSTATUS(status) != 255 &&
	    (strstr(error, "no sessions") != NULL ||
	    strstr(error, "no server running") != NULL ||
	    strstr(error, "error connecting to") != NULL)) {
		remote_message(rh, "no sessions left on remote");
		remote_destroy_sessions(rh);
		remote_free_tree(&rh->sessions);
		rh->mounted = 0;
		rh->retries = 0;
		rh->state = REMOTE_DISCONNECTED;
		return;
	}

	/* Trying again will not help (and may get us banned). */
	if (connecting && (strstr(error, "Permission denied") != NULL ||
	    strstr(error, "Host key verification failed") != NULL)) {
		rh->state = REMOTE_FAILED;
		remote_mark_sessions(rh, 0);
		remote_message(rh, "%s; use remote-refresh to sign in", error);
		return;
	}

	/*
	 * If the remote ended the connection itself then probably the last
	 * session was closed: check at once, and quietly.
	 */
	rh->state = REMOTE_RETRYING;
	if (rc->exited && !connecting) {
		tv.tv_usec = 100000;
		evtimer_add(&rh->retry_timer, &tv);
		return;
	}
	delay = (rh->retries < 5) ? (1U << rh->retries) : REMOTE_RETRY_MAX;
	if (rh->retries++ == 0)
		remote_message(rh, "connection lost, reconnecting");
	remote_mark_sessions(rh, 0);
	tv.tv_sec = delay;
	evtimer_add(&rh->retry_timer, &tv);
}

static void
remote_complete_cb(struct job *job)
{
	struct remote_conn	*rc = job_get_data(job), *loop;
	struct remote_host	*rh = rc->rh;

	rc->job = NULL;
	log_debug("remote: %s: connection for $%u ended", rh->name,
	    rc->session);

	if (!rc->primary) {
		/* If the session still exists, a refresh will reconnect it. */
		if (rh->state == REMOTE_READY)
			remote_schedule_refresh(rh, rc->exited ? 50 : 3000);
		return;
	}

	/* Hand over to another connection if there is one. */
	rc->primary = 0;
	TAILQ_FOREACH(loop, &rh->conns, entry) {
		if (loop->state == REMOTE_READY && loop->job != NULL) {
			loop->primary = 1;
			rh->discovering = rh->rediscover = 0;
			remote_schedule_refresh(rh, rc->exited ? 50 : 1000);
			return;
		}
	}
	remote_lost(rh, rc, job_get_status(job));

	/* rc itself is freed by remote_free_cb, invoked next by job_free(). */
}

static void
remote_free_lines(struct remote_conn *rc)
{
	u_int	i;

	for (i = 0; i < rc->nlines; i++)
		free(rc->lines[i]);
	free(rc->lines);
	rc->lines = NULL;
	rc->nlines = 0;
}

static void
remote_free_cb(void *data)
{
	struct remote_conn	*rc = data;
	struct remote_cmd	*rcmd, *rcmd1;

	TAILQ_FOREACH_SAFE(rcmd, &rc->cmds, entry, rcmd1) {
		TAILQ_REMOVE(&rc->cmds, rcmd, entry);
		free(rcmd);
	}
	TAILQ_REMOVE(&rc->rh->conns, rc, entry);
	remote_free_lines(rc);
	free(rc->block_guard);
	free(rc->pane_state);
	if (rc->pane_saved != NULL)
		evbuffer_free(rc->pane_saved);
	free(rc);
}

static struct window *
remote_find_window(struct remote_host *rh, u_int id)
{
	struct window	*w;

	if (id == UINT_MAX)
		return (NULL);
	RB_FOREACH(w, windows, &windows) {
		if (w->remote == rh && w->remote_window == id &&
		    !TAILQ_EMPTY(&w->winlinks))
			return (w);
	}
	return (NULL);
}

static struct window_pane *
remote_find_pane(struct remote_host *rh, u_int id)
{
	struct window_pane	*wp;

	if (id == UINT_MAX)
		return (NULL);
	RB_FOREACH(wp, window_pane_tree, &all_window_panes) {
		if (wp->remote == rh && wp->remote_pane == id)
			return (wp);
	}
	return (NULL);
}

/*
 * Ask for a pane's current content. Control mode only streams new output, so
 * without this a pane is blank until the application next draws. This is sent
 * on the connection which streams the pane so that the reply is ordered with
 * its %output; until that is ready the pane stays unseeded.
 */
static void
remote_seed_pane(struct window_pane *wp)
{
	struct remote_conn	*rc;
	u_int			 id = wp->remote_pane;

	if (wp->remote == NULL || id == UINT_MAX ||
	    (wp->flags & PANE_REMOTESEEDED))
		return;
	rc = remote_find_conn(wp->remote, wp->window->remote_session);
	if (rc == NULL || rc->state != REMOTE_READY)
		return;
	wp->flags |= PANE_REMOTESEEDED;

	/* Unknown formats are empty on older versions, hence the #{?}. */
	remote_send(rc, REPLY_STATE, id, "display-message -p -t %%%u '"
	    "#{cursor_x} #{cursor_y} #{pane_height} #{?alternate_on,1,0} "
	    "#{?mouse_standard_flag,1,0} #{?mouse_button_flag,1,0} "
	    "#{?mouse_all_flag,1,0} #{?mouse_sgr_flag,1,0} "
	    "#{?cursor_flag,1,0} #{?keypad_cursor_flag,1,0} "
	    "#{?keypad_flag,1,0} #{?wrap_flag,1,0} "
	    "#{?bracket_paste_flag,1,0} "
	    "#{?alternate_on,#{alternate_saved_x} #{alternate_saved_y},0 0}'",
	    id);
	/* The screen behind a full-screen application, if there is one. */
	remote_send(rc, REPLY_SAVED, id, "capture-pane -apeq -t %%%u", id);
	remote_send(rc, REPLY_CAPTURE, id,
	    "capture-pane -peq -S -%u -t %%%u", REMOTE_HISTORY, id);
}

/* Seed any pane which needs it, optionally all those of one session. */
static void
remote_seed_panes(struct remote_host *rh, u_int again)
{
	struct window_pane	*wp;

	RB_FOREACH(wp, window_pane_tree, &all_window_panes) {
		if (wp->remote != rh)
			continue;
		if (again != UINT_MAX && wp->window->remote_session == again)
			wp->flags &= ~PANE_REMOTESEEDED;
		remote_seed_pane(wp);
	}
}

/* Replay a captured screen into a pane. */
static void
remote_replay(struct remote_conn *rc, struct window_pane *wp)
{
	struct evbuffer	*evb;
	u_int		 x, y, sy, i, first, savedx, savedy;
	int		 alt, ms, mb, ma, mg, cur, ck, kp, wrap, bp;

	if (rc->pane_state == NULL || sscanf(rc->pane_state,
	    "%u %u %u %d %d %d %d %d %d %d %d %d %d %u %u", &x, &y, &sy, &alt,
	    &ms, &mb, &ma, &mg, &cur, &ck, &kp, &wrap, &bp, &savedx,
	    &savedy) != 15)
		return;

	evb = evbuffer_new();
	if (evb == NULL)
		fatalx("out of memory");
	evbuffer_add_printf(evb, "\033[?1049l\033c\033[H\033[2J\033[3J");
	evbuffer_add_printf(evb, "\033[?7l");

	/* The screen is the last lines, anything before that is history. */
	first = (rc->nlines > sy) ? rc->nlines - sy : 0;
	for (i = 0; i < rc->nlines; i++) {
		if (i == first && alt) {
			/* Push the history off the screen first. */
			for (; i > 0 && sy > 0; sy--)
				evbuffer_add(evb, "\r\n", 2);
			evbuffer_add_printf(evb, "\033[H");
			if (rc->pane_saved != NULL)
				evbuffer_add_buffer(evb, rc->pane_saved);
			evbuffer_add_printf(evb, "\033[m\017\033[%u;%uH"
			    "\033[?1049h\033[H", savedy + 1, savedx + 1);
		} else if (i != 0)
			evbuffer_add(evb, "\r\n", 2);
		evbuffer_add(evb, rc->lines[i], strlen(rc->lines[i]));
	}

	evbuffer_add_printf(evb, "\033[m\017\033[%u;%uH", y + 1, x + 1);
	if (wrap)
		evbuffer_add_printf(evb, "\033[?7h");
	if (!cur)
		evbuffer_add_printf(evb, "\033[?25l");
	if (ck)
		evbuffer_add_printf(evb, "\033[?1h");
	if (kp)
		evbuffer_add_printf(evb, "\033=");
	if (bp)
		evbuffer_add_printf(evb, "\033[?2004h");
	if (ms)
		evbuffer_add_printf(evb, "\033[?1000h");
	if (mb)
		evbuffer_add_printf(evb, "\033[?1002h");
	if (ma)
		evbuffer_add_printf(evb, "\033[?1003h");
	if (mg)
		evbuffer_add_printf(evb, "\033[?1006h");

	input_parse_buffer(wp, EVBUFFER_DATA(evb), EVBUFFER_LENGTH(evb));
	wp->flags |= PANE_CHANGED;
	evbuffer_free(evb);
}

/* Parse: $id:name */
static void
remote_parse_session(struct remote_host *rh, const char *line)
{
	struct remote_session	*rs;
	u_int			 id;
	int			 n = 0;

	if (sscanf(line, "$%u:%n", &id, &n) != 1 || n == 0)
		return;
	rs = xcalloc(1, sizeof *rs);
	rs->id = id;
	rs->name = xstrdup(line + n);
	TAILQ_INIT(&rs->windows);
	TAILQ_INSERT_TAIL(&rh->sessions, rs, entry);
}

/* Parse: $session:@window:active:layout:visible:name */
static void
remote_parse_window(struct remote_host *rh, const char *line)
{
	struct remote_session	*rs;
	struct remote_window	*rw;
	const char		*name, *visible;
	u_int			 sid, wid;
	int			 active, n = 0;

	if (sscanf(line, "$%u:@%u:%d:%n", &sid, &wid, &active, &n) != 3 ||
	    n == 0 || (visible = strchr(line + n, ':')) == NULL ||
	    (name = strchr(visible + 1, ':')) == NULL)
		return;
	TAILQ_FOREACH(rs, &rh->sessions, entry) {
		if (rs->id == sid)
			break;
	}
	if (rs == NULL)
		return;

	rw = xcalloc(1, sizeof *rw);
	rw->id = wid;
	rw->active = active;
	rw->layout = xstrndup(line + n, visible - (line + n));
	rw->visible = xstrndup(visible + 1, name - (visible + 1));
	rw->name = xstrdup(name + 1);
	TAILQ_INSERT_TAIL(&rs->windows, rw, entry);
}

/*
 * Extract the pane ids from a layout in cell order, the order in which
 * layout_parse() assigns panes. A pane is "SXxSY,XOFF,YOFF,ID"; for other
 * cells '{' or '[' follows the offsets.
 */
static u_int
remote_layout_panes(const char *layout, u_int *ids, u_int max)
{
	const char	*cp;
	u_int		 n = 0, sx, sy, xoff, yoff, id;
	int		 used;

	if ((cp = strchr(layout, ',')) == NULL)
		return (0);
	cp++;
	while (*cp != '\0') {
		if (sscanf(cp, "%ux%u,%u,%u%n", &sx, &sy, &xoff, &yoff,
		    &used) != 4) {
			cp++;
			continue;
		}
		cp += used;
		if (*cp == ',' && sscanf(cp, ",%u%n", &id, &used) == 1) {
			if (n == max)
				return (0);
			ids[n++] = id;
			cp += used;
		}
	}
	return (n);
}

/* Add a proxy pane to a window. Position doesn't matter. */
static struct window_pane *
remote_add_pane(struct window *w, struct cmdq_item *item)
{
	struct spawn_context	 sc;
	struct winlink		*wl;
	struct window_pane	*wp;
	struct layout_cell	*lc = NULL;
	char			*cause = NULL;

	TAILQ_FOREACH(wl, &w->winlinks, wentry) {
		if (wl->session->remote == w->remote)
			break;
	}
	if (wl == NULL)
		return (NULL);

	/* The real layout is applied later so just make space. */
	for (;;) {
		TAILQ_FOREACH(wp, &w->panes, entry) {
			lc = layout_split_pane(wp, LAYOUT_TOPBOTTOM, -1, 0);
			if (lc != NULL)
				break;
		}
		if (lc != NULL)
			break;
		if (w->sy + 20 > WINDOW_MAXIMUM)
			return (NULL);
		layout_resize(w, w->sx, w->sy + 20);
		window_resize(w, w->sx, w->sy + 20, -1, -1);
	}

	memset(&sc, 0, sizeof sc);
	sc.item = item;
	sc.s = wl->session;
	sc.wl = wl;
	sc.wp0 = wp;
	sc.lc = lc;
	sc.flags = SPAWN_DETACHED|SPAWN_NONOTIFY;
	wp = spawn_pane(&sc, &cause);
	if (wp == NULL) {
		log_debug("remote: add pane failed: %s", cause);
		free(cause);
	}
	return (wp);
}

/*
 * Make a local window match a remote layout: remove panes which have gone, add
 * new ones, put them in the same order and apply the geometry.
 */
static void
remote_apply_layout(struct remote_host *rh, struct window *w,
    const char *layout, struct cmdq_item *item)
{
	struct window_pane	*wp, *wp1;
	u_int			 ids[256], n, i, sx, sy, spare = 0, need = 0;
	char			*cause = NULL;

	n = remote_layout_panes(layout, ids, nitems(ids));
	if (n == 0 || sscanf(layout, "%*[^,],%ux%u", &sx, &sy) != 2)
		return;
	if (w->remote_layout != NULL && strcmp(w->remote_layout, layout) == 0 &&
	    window_count_panes(w) == n && w->sx == sx && w->sy == sy)
		return;
	server_unzoom_window(w);

	/* Panes with no id yet are waiting for the reply to a split. */
	TAILQ_FOREACH(wp, &w->panes, entry) {
		if (wp->remote_pane == UINT_MAX)
			spare++;
	}
	for (i = 0; i < n; i++) {
		wp = remote_find_pane(rh, ids[i]);
		if (wp == NULL || wp->window != w)
			need++;
	}
	rh->mirroring++;
	for (; need > spare; spare++) {
		if (remote_add_pane(w, item) == NULL)
			break;
	}
	rh->mirroring--;
	if (need > spare)
		return;

	/* Work out which pane is which, in layout order. */
	for (i = 0; i < n; i++) {
		TAILQ_FOREACH(wp, &w->panes, entry) {
			if (wp->remote == rh && wp->remote_pane == ids[i])
				break;
		}
		if (wp == NULL) {
			TAILQ_FOREACH(wp, &w->panes, entry) {
				if (wp->remote == rh &&
				    wp->remote_pane == UINT_MAX)
					break;
			}
			if (wp == NULL)
				return;
			wp->remote_pane = ids[i];
			wp->flags &= ~PANE_REMOTESEEDED;
		}
		TAILQ_REMOVE(&w->panes, wp, entry);
		TAILQ_INSERT_TAIL(&w->panes, wp, entry);
	}

	/* Those we want are now last, so any others are first. */
	i = window_count_panes(w);
	TAILQ_FOREACH_SAFE(wp, &w->panes, entry, wp1) {
		if (i-- <= n)
			break;
		if (wp->remote == rh && wp->remote_pane == UINT_MAX)
			continue;
		server_client_remove_pane(wp);
		layout_close_pane(wp);
		window_remove_pane(w, wp);
	}

	if (layout_parse(w, layout, &cause) != 0) {
		log_debug("remote: @%u layout %s: %s", w->id, layout, cause);
		free(cause);
	} else {
		free(w->remote_layout);
		w->remote_layout = xstrdup(layout);
	}
	server_redraw_window(w);
	remote_seed_panes(rh, UINT_MAX);
}

/*
 * The remote id of the pane which is zoomed here, or UINT_MAX if none.
 * UINT_MAX - 1 is a pane which doesn't have an id yet.
 */
static u_int
remote_local_zoom(struct window *w)
{
	struct window_pane	*wp;

	if ((~w->flags & WINDOW_ZOOMED) || w->layout_root == NULL)
		return (UINT_MAX);
	wp = w->layout_root->wp;
	if (wp == NULL || wp->remote != w->remote ||
	    wp->remote_pane == UINT_MAX)
		return (UINT_MAX - 1);
	return (wp->remote_pane);
}

/* Is the remote yet to reply to a zoom? */
static int
remote_zoom_pending(struct window *w)
{
	struct remote_conn	*rc;
	struct remote_cmd	*rcmd;

	TAILQ_FOREACH(rc, &w->remote->conns, entry) {
		TAILQ_FOREACH(rcmd, &rc->cmds, entry) {
			if (rcmd->type == REPLY_ZOOM && rcmd->id == w->id)
				return (1);
		}
	}
	return (0);
}

/*
 * Tell the remote if the zoomed pane has changed here, so that programs know
 * their real size. "resize-pane" with no size only unzooms, so with it these
 * do the right thing whatever the remote's state.
 */
static enum cmd_retval
remote_zoom_cb(__unused struct cmdq_item *item, void *data)
{
	struct window		*w;
	struct window_pane	*wp;
	struct remote_conn	*rc;
	u_int			 id = *(u_int *)data, zoom;

	free(data);
	if ((w = window_find_by_id(id)) == NULL || w->remote == NULL ||
	    w->remote_window == UINT_MAX)
		return (CMD_RETURN_NORMAL);
	zoom = remote_local_zoom(w);
	if (zoom == w->remote_zoom || zoom == UINT_MAX - 1)
		return (CMD_RETURN_NORMAL);

	TAILQ_FOREACH(wp, &w->panes, entry) {
		if (wp->remote == w->remote && wp->remote_pane != UINT_MAX &&
		    (zoom == UINT_MAX || wp->remote_pane == zoom))
			break;
	}
	if (wp == NULL || (rc = remote_pane_conn(wp)) == NULL)
		return (CMD_RETURN_NORMAL); /* sent when reconnected */

	if (zoom == UINT_MAX) {
		remote_send(rc, REPLY_ZOOM, w->id, "resize-pane -t %%%u",
		    wp->remote_pane);
	} else {
		remote_send(rc, REPLY_IGNORE, 0, "resize-pane -t %%%u", zoom);
		remote_send(rc, REPLY_ZOOM, w->id, "resize-pane -Z -t %%%u",
		    zoom);
	}
	w->remote_zoom = zoom;
	return (CMD_RETURN_NORMAL);
}

/*
 * A window has been zoomed or unzoomed. Many commands do both, so wait until
 * the current one has finished to see if there is really a change.
 */
void
remote_zoom_changed(struct window *w)
{
	u_int	*id;

	id = xmalloc(sizeof *id);
	*id = w->id;
	cmdq_append(NULL, cmdq_get_callback(remote_zoom_cb, id));
}

/*
 * Apply a remote layout and zoom. The remote's zoom is used unless it has been
 * changed here and the remote doesn't know yet.
 */
static void
remote_apply_window(struct remote_host *rh, struct window *w,
    const char *layout, const char *visible, struct cmdq_item *item)
{
	struct window_pane	*wp;
	u_int			 ids[256], id, zoom, want, local;

	zoom = UINT_MAX;
	if (remote_layout_panes(visible, ids, nitems(ids)) == 1) {
		id = ids[0];
		if (remote_layout_panes(layout, ids, nitems(ids)) > 1)
			zoom = id;
	}

	local = remote_local_zoom(w);
	wp = (local == UINT_MAX) ? NULL : w->layout_root->wp;
	if (remote_zoom_pending(w))
		want = local;
	else {
		want = (local == w->remote_zoom) ? zoom : local;
		w->remote_zoom = zoom;
	}
	id = (wp == NULL) ? UINT_MAX : wp->id;

	remote_apply_layout(rh, w, layout, item);

	/* The pane may have been closed by the new layout. */
	if (want == UINT_MAX)
		wp = NULL;
	else if (want == local)
		wp = window_pane_find_by_id(id);
	else
		wp = remote_find_pane(rh, want);
	if (wp != NULL && wp->window != w)
		wp = NULL;
	if ((w->flags & WINDOW_ZOOMED) && w->layout_root->wp != wp)
		server_unzoom_window(w);
	if (wp != NULL && (~w->flags & WINDOW_ZOOMED)) {
		window_zoom(wp);
		server_redraw_window(w);
	}
	remote_zoom_changed(w);
}

/* Create or update the local copy of a remote window. */
static void
remote_sync_window(struct remote_host *rh, struct session *s,
    struct remote_window *rw, struct cmdq_item *item)
{
	struct remote_session	*rs;
	struct remote_window	*loop;
	struct window		*w;
	struct winlink		*wl;
	struct spawn_context	 sc;
	char			*cause = NULL;

	w = remote_find_window(rh, rw->id);
	if (w == NULL) {
		memset(&sc, 0, sizeof sc);
		sc.item = item;
		sc.s = s;
		sc.idx = -1;
		sc.name = (char *)"remote";	/* set properly below */
		sc.flags = SPAWN_DETACHED;
		rh->mirroring++;
		wl = spawn_window(&sc, &cause);
		rh->mirroring--;
		if (wl == NULL) {
			log_debug("remote: new window failed: %s", cause);
			free(cause);
			return;
		}
		w = wl->window;
		w->remote = rh;
		w->remote_window = rw->id;
	} else if (!session_has(s, w)) {
		/* Linked into more than one remote session. */
		if (session_attach(s, w, -1, &cause) == NULL) {
			free(cause);
			return;
		}
	}

	/* If in several sessions, take output from the first. */
	TAILQ_FOREACH(rs, &rh->sessions, entry) {
		TAILQ_FOREACH(loop, &rs->windows, entry) {
			if (loop->id == rw->id)
				break;
		}
		if (loop != NULL) {
			w->remote_session = rs->id;
			break;
		}
	}

	if (strcmp(w->name, rw->name) != 0)
		window_set_name(w, rw->name);
	remote_apply_window(rh, w, rw->layout, rw->visible, item);
	server_status_window(w);
}

/* Create or update the local copy of a remote session. */
static void
remote_sync_session(struct remote_host *rh, struct remote_session *rs,
    struct cmdq_item *item)
{
	struct session		*s;
	struct remote_window	*rw;
	struct winlink		*wl, *wl1;
	struct window		*w;
	char			*name, *tmp;
	int			 new = 0;

	if (TAILQ_EMPTY(&rs->windows))
		return;

	RB_FOREACH(s, sessions, &sessions) {
		if (s->remote == rh && s->remote_id == rs->id)
			break;
	}
	xasprintf(&tmp, "%s/%s", rh->name, rs->name);
	name = clean_name(tmp, "#:.");
	free(tmp);
	if (name == NULL)
		return;
	if (s == NULL) {
		if (session_find(name) != NULL) {
			log_debug("remote: session %s exists", name);
			free(name);
			return;
		}
		s = session_create(NULL, name, find_home() == NULL ? "/" :
		    find_home(), environ_create(),
		    options_create(global_s_options), NULL);
		options_set_number(s->options, "detach-on-destroy", 2);
		s->remote = rh;
		s->remote_id = rs->id;
		s->remote_session = xstrdup(rs->name);
		new = 1;
	} else if (strcmp(s->remote_session, rs->name) != 0) {
		/* Renamed on the remote. */
		free(s->remote_session);
		s->remote_session = xstrdup(rs->name);
		if (session_find(name) == NULL) {
			RB_REMOVE(sessions, &sessions, s);
			free(s->name);
			s->name = xstrdup(name);
			RB_INSERT(sessions, &sessions, s);
			server_status_session(s);
			notify_session("session-renamed", s);
		}
	}
	free(name);

	TAILQ_FOREACH(rw, &rs->windows, entry)
		remote_sync_window(rh, s, rw, item);
	if (RB_EMPTY(&s->windows)) {
		session_destroy(s, 0, __func__);
		return;
	}

	/* Remove windows which are no longer in the remote session. */
	RB_FOREACH_SAFE(wl, winlinks, &s->windows, wl1) {
		w = wl->window;
		if (w->remote != rh || w->remote_window == UINT_MAX)
			continue;
		TAILQ_FOREACH(rw, &rs->windows, entry) {
			if (rw->id == w->remote_window)
				break;
		}
		if (rw != NULL)
			continue;
		if (session_detach(s, wl)) {
			remote_destroy_session(s);
			return;
		}
	}

	if (new) {
		TAILQ_FOREACH(rw, &rs->windows, entry) {
			w = remote_find_window(rh, rw->id);
			if (rw->active && w != NULL &&
			    (wl = winlink_find_by_window(&s->windows, w)) !=
			    NULL)
				session_select(s, wl->idx);
		}
		notify_session("session-created", s);
	}
	server_redraw_session(s);
}

/*
 * Make local sessions match the tree just received. This updates them in place
 * so that clients stay where they are. It runs from the command queue because
 * creating windows needs an item.
 */
static enum cmd_retval
remote_sync_cb(struct cmdq_item *item, void *data)
{
	char			*name = data, *cmd;
	struct remote_host	*rh = remote_find(name);
	struct remote_session	*rs;
	struct remote_window	*rw;
	struct session		*s, *s1;
	struct window		*w;

	free(name);
	if (rh == NULL || rh->state != REMOTE_READY || !rh->discovering)
		return (CMD_RETURN_NORMAL);

	TAILQ_FOREACH(rs, &rh->sessions, entry)
		remote_sync_session(rh, rs, item);
	RB_FOREACH_SAFE(s, sessions, &sessions, s1) {
		if (s->remote != rh)
			continue;
		TAILQ_FOREACH(rs, &rh->sessions, entry) {
			if (rs->id == s->remote_id)
				break;
		}
		if (rs == NULL)
			remote_destroy_session(s);
	}

	/* Windows which have gone may still be linked into local sessions. */
	do {
		RB_FOREACH(w, windows, &windows) {
			if (w->remote != rh || w->remote_window == UINT_MAX ||
			    TAILQ_EMPTY(&w->winlinks))
				continue;
			TAILQ_FOREACH(rs, &rh->sessions, entry) {
				TAILQ_FOREACH(rw, &rs->windows, entry) {
					if (rw->id == w->remote_window)
						break;
				}
				if (rw != NULL)
					break;
			}
			if (rs == NULL) {
				server_kill_window(w, 1);
				break;
			}
		}
	} while (w != NULL);
	recalculate_sizes();

	/* Each session needs its own connection to stream output. */
	TAILQ_FOREACH(rs, &rh->sessions, entry) {
		if (remote_find_conn(rh, rs->id) != NULL)
			continue;
		xasprintf(&cmd, "tmux -C attach-session -t '$%u'", rs->id);
		remote_spawn_conn(rh, cmd, rs->id, 0);
		free(cmd);
	}
	remote_seed_panes(rh, UINT_MAX);

	if (rh->mounted && rh->retries != 0)
		remote_message(rh, "reconnected");
	remote_mark_sessions(rh, 1);
	rh->mounted = 1;
	rh->retries = 0;

	rh->discovering = 0;
	if (rh->rediscover) {
		rh->rediscover = 0;
		remote_schedule_refresh(rh, 50);
	}
	return (CMD_RETURN_NORMAL);
}

/* Tell the remote what size a session's windows should be. */
static void
remote_send_size(struct remote_conn *rc)
{
	struct session	*s;
	struct winlink	*wl;
	struct window	*w;

	RB_FOREACH(s, sessions, &sessions) {
		if (s->remote == rc->rh && s->remote_id == rc->session)
			break;
	}
	if (s == NULL || s->curw == NULL)
		return;
	w = s->curw->window;
	if (w->remote_sx == 0) {
		RB_FOREACH(wl, winlinks, &s->windows) {
			if (wl->window->remote_sx != 0) {
				w = wl->window;
				break;
			}
		}
	}
	if (w->remote_sx != 0)
		remote_send(rc, REPLY_IGNORE, 0, "refresh-client -C %ux%u",
		    w->remote_sx, w->remote_sy);
}

/* A connection now knows its session, so bring its panes up to date. */
static void
remote_conn_live(struct remote_conn *rc)
{
	remote_send_size(rc);
	remote_seed_panes(rc->rh, rc->session);
}

/* A new window was created on the remote for a local one. */
static void
remote_reply_newwindow(struct remote_conn *rc, u_int id, int error)
{
	struct window		*w;
	struct window_pane	*wp;
	u_int			 wid, pid;
	int			 n = 0;

	RB_FOREACH(w, windows, &windows) {
		if (w->id == id)
			break;
	}
	if (w == NULL || w->remote != rc->rh || w->remote_window != UINT_MAX ||
	    TAILQ_EMPTY(&w->winlinks))
		return;
	wp = TAILQ_FIRST(&w->panes);
	if (error || rc->nlines == 0 || wp == NULL ||
	    sscanf(rc->lines[0], "@%u %%%u %n", &wid, &pid, &n) != 2) {
		remote_message(rc->rh, "new window failed: %s",
		    rc->nlines == 0 ? "no reply" : rc->lines[0]);
		server_kill_window(w, 1);
		return;
	}
	w->remote_window = wid;
	wp->remote_pane = pid;
	options_set_number(w->options, "automatic-rename", 0);
	if (n != 0)
		window_set_name(w, rc->lines[0] + n);
	remote_seed_pane(wp);
}

/* A pane was split on the remote for a local one. */
static void
remote_reply_split(struct remote_conn *rc, u_int id, int error)
{
	struct window_pane	*wp = window_pane_find_by_id(id);
	u_int			 pid;

	if (wp == NULL || wp->remote != rc->rh || wp->remote_pane != UINT_MAX)
		return; /* already identified from the layout */
	if (error || rc->nlines == 0 ||
	    sscanf(rc->lines[0], "%%%u", &pid) != 1) {
		remote_message(rc->rh, "split failed: %s",
		    rc->nlines == 0 ? "no reply" : rc->lines[0]);
		server_kill_pane(wp);
		return;
	}
	if (remote_find_pane(rc->rh, pid) != NULL) {
		server_kill_pane(wp);
		return;
	}
	wp->remote_pane = pid;
	remote_seed_pane(wp);
	remote_zoom_changed(wp->window);
}

/* Handle the reply to one of our commands. */
static void
remote_handle_reply(struct remote_conn *rc, int error)
{
	struct remote_host	*rh = rc->rh;
	struct remote_cmd	*rcmd = TAILQ_FIRST(&rc->cmds);
	struct window_pane	*wp;
	u_int			 i;

	if (rcmd == NULL)
		return;
	TAILQ_REMOVE(&rc->cmds, rcmd, entry);
	if (error)
		log_debug("remote: %s: command failed: %s", rh->name,
		    rc->nlines == 0 ? "" : rc->lines[0]);

	switch (rcmd->type) {
	case REPLY_IGNORE:
		break;
	case REPLY_WHOAMI:
		if (!error && rc->nlines != 0 &&
		    sscanf(rc->lines[0], "$%u", &rc->session) == 1)
			remote_conn_live(rc);
		break;
	case REPLY_SESSIONS:
		if (error || !rc->primary)
			break;
		remote_free_tree(&rh->sessions);
		for (i = 0; i < rc->nlines; i++)
			remote_parse_session(rh, rc->lines[i]);
		break;
	case REPLY_WINDOWS:
		if (!rc->primary)
			break;
		if (error || TAILQ_EMPTY(&rh->sessions)) {
			rh->discovering = 0;
			break;
		}
		for (i = 0; i < rc->nlines; i++)
			remote_parse_window(rh, rc->lines[i]);
		cmdq_append(NULL, cmdq_get_callback(remote_sync_cb,
		    xstrdup(rh->name)));
		break;
	case REPLY_NEWWINDOW:
		remote_reply_newwindow(rc, rcmd->id, error);
		break;
	case REPLY_SPLIT:
		remote_reply_split(rc, rcmd->id, error);
		break;
	case REPLY_STATE:
		free(rc->pane_state);
		rc->pane_state = NULL;
		if (!error && rc->nlines != 0)
			rc->pane_state = xstrdup(rc->lines[0]);
		break;
	case REPLY_SAVED:
		if (rc->pane_saved != NULL)
			evbuffer_free(rc->pane_saved);
		rc->pane_saved = NULL;
		if (error || rc->nlines == 0)
			break;
		if ((rc->pane_saved = evbuffer_new()) == NULL)
			fatalx("out of memory");
		for (i = 0; i < rc->nlines; i++) {
			evbuffer_add_printf(rc->pane_saved, "%s%s",
			    i == 0 ? "" : "\r\n", rc->lines[i]);
		}
		break;
	case REPLY_CAPTURE:
		wp = remote_find_pane(rh, rcmd->id);
		if (!error && wp != NULL)
			remote_replay(rc, wp);
		break;
	case REPLY_ZOOM:
		/* A list of windows sent before this may be out of date. */
		if (!rc->primary)
			remote_schedule_refresh(rh, 50);
		break;
	}
	free(rcmd);
}

/* The control client has attached. */
static void
remote_conn_ready(struct remote_conn *rc)
{
	struct remote_host	*rh = rc->rh;

	rc->state = REMOTE_READY;
	if (!rc->primary) {
		remote_conn_live(rc);
		return;
	}
	rh->state = REMOTE_READY;
	free(rh->error);
	rh->error = NULL;
	remote_send(rc, REPLY_WHOAMI, 0, "display-message -p '#{session_id}'");
	rh->discovering = 0;
	remote_refresh(rh);
}

/*
 * Decode control mode output, where some characters are escaped as \NNN.
 * Returns the number of bytes.
 */
static size_t
remote_decode_output(const char *in, u_char *out)
{
	size_t	len = 0;

	while (*in != '\0') {
		if (in[0] == '\\' && in[1] >= '0' && in[1] <= '3' &&
		    in[2] >= '0' && in[2] <= '7' &&
		    in[3] >= '0' && in[3] <= '7') {
			out[len++] = ((in[1] - '0') << 6) |
			    ((in[2] - '0') << 3) | (in[3] - '0');
			in += 4;
		} else
			out[len++] = *in++;
	}
	return (len);
}

/* Handle: %output %<pane> <data> */
static void
remote_parse_output(struct remote_conn *rc, const char *line)
{
	struct window_pane	*wp;
	const char		*data;
	u_char			*buf;
	size_t			 len;
	u_int			 id;

	if (sscanf(line, "%%%u", &id) != 1 ||
	    (data = strchr(line, ' ')) == NULL)
		return;
	data++;

	/*
	 * A window linked to several sessions is streamed by each, so only
	 * take it from one. Output for a pane not yet known can be dropped
	 * because its content is fetched when it is.
	 */
	wp = remote_find_pane(rc->rh, id);
	if (wp == NULL || wp->window->remote_session != rc->session)
		return;

	buf = xmalloc(strlen(data) + 1);
	len = remote_decode_output(data, buf);
	if (len > 0) {
		input_parse_buffer(wp, buf, len);
		wp->flags |= PANE_CHANGED;
	}
	free(buf);
}

/* Data for a queued layout change. */
struct remote_layout_data {
	char	*name;
	char	*layout;
	char	*visible;
	u_int	 window;
};

static enum cmd_retval
remote_layout_cb(struct cmdq_item *item, void *data)
{
	struct remote_layout_data	*rl = data;
	struct remote_host		*rh = remote_find(rl->name);
	struct window			*w;

	if (rh != NULL && (w = remote_find_window(rh, rl->window)) != NULL)
		remote_apply_window(rh, w, rl->layout, rl->visible, item);
	free(rl->name);
	free(rl->layout);
	free(rl->visible);
	free(rl);
	return (CMD_RETURN_NORMAL);
}

/* Handle a notification. */
static void
remote_parse_notification(struct remote_conn *rc, const char *line)
{
	struct remote_host		*rh = rc->rh;
	struct remote_layout_data	*rl;
	struct window			*w;
	const char			*cp;
	u_int				 id;
	int				 n = 0;

	if (strncmp(line, "%output ", 8) == 0) {
		remote_parse_output(rc, line + 8);
		return;
	}
	if (strncmp(line, "%exit", 5) == 0) {
		rc->exited = 1;
		return;
	}
	if (sscanf(line, "%%session-changed $%u ", &id) == 1) {
		if (rc->session != id && rc->session != UINT_MAX) {
			rc->session = id;
			remote_schedule_refresh(rh, 50);
		}
		return;
	}
	if (strncmp(line, "%sessions-changed", 17) == 0 ||
	    strncmp(line, "%session-renamed ", 17) == 0) {
		remote_schedule_refresh(rh, 50);
		return;
	}

	/* The rest are about windows. */
	if ((cp = strstr(line, " @")) == NULL ||
	    sscanf(cp, " @%u%n", &id, &n) != 1)
		return;
	w = remote_find_window(rh, id);
	cp += n;
	if (*cp == ' ')
		cp++;

	if (strncmp(line, "%window-add ", 12) == 0 ||
	    strncmp(line, "%unlinked-window-add ", 21) == 0) {
		if (w == NULL)
			remote_schedule_refresh(rh, 50);
	} else if (strncmp(line, "%window-close ", 14) == 0 ||
	    strncmp(line, "%unlinked-window-close ", 23) == 0) {
		if (w != NULL)
			remote_schedule_refresh(rh, 10);
	} else if (strncmp(line, "%window-renamed ", 16) == 0 ||
	    strncmp(line, "%unlinked-window-renamed ", 25) == 0) {
		if (w != NULL && strcmp(w->name, cp) != 0) {
			window_set_name(w, cp);
			server_status_window(w);
		}
	} else if (strncmp(line, "%layout-change ", 15) == 0 && w != NULL) {
		rl = xcalloc(1, sizeof *rl);
		rl->name = xstrdup(rh->name);
		rl->layout = xstrndup(cp, strcspn(cp, " "));
		cp += strcspn(cp, " ");
		if (*cp == ' ')
			cp++;
		rl->visible = xstrndup(cp, strcspn(cp, " "));
		rl->window = id;
		cmdq_append(NULL, cmdq_get_callback(remote_layout_cb, rl));
	}
}

/*
 * Parse a line of control mode output. Everything between %begin and the
 * matching %end or %error is the reply to a command, even if it looks like a
 * notification. The last of the flags is set for commands sent by us.
 */
static void
remote_parse_line(struct remote_conn *rc, const char *line)
{
	const char	*guard;
	int		 error;

	if (!rc->in_block) {
		if (strncmp(line, "%begin ", 7) == 0) {
			rc->in_block = 1;
			free(rc->block_guard);
			rc->block_guard = xstrdup(line + 7);
			guard = strrchr(line, ' ');
			rc->block_ours = (atoi(guard + 1) & 1);
		} else if (*line == '%')
			remote_parse_notification(rc, line);
		else if (*line != '\0' && rc->state == REMOTE_CONNECTING) {
			/* Probably an error from ssh or tmux. */
			if (rc->primary)
				remote_update_error(rc->rh, line);
		}
		return;
	}

	error = (strncmp(line, "%error ", 7) == 0);
	guard = error ? line + 7 : line + 5;
	if ((!error && strncmp(line, "%end ", 5) != 0) ||
	    strcmp(guard, rc->block_guard) != 0) {
		rc->lines = xreallocarray(rc->lines, rc->nlines + 1,
		    sizeof *rc->lines);
		rc->lines[rc->nlines++] = xstrdup(line);
		return;
	}
	rc->in_block = 0;

	if (rc->state == REMOTE_CONNECTING) {
		if (!error)
			remote_conn_ready(rc);
		else if (rc->primary && rc->nlines != 0)
			remote_update_error(rc->rh, rc->lines[0]);
	} else if (rc->block_ours)
		remote_handle_reply(rc, error);
	remote_free_lines(rc);
}

static void
remote_update_cb(struct job *job)
{
	struct remote_conn	*rc = job_get_data(job);
	struct bufferevent	*bev = job_get_event(job);
	char			*line;

	if (bev == NULL)
		return;
	while ((line = evbuffer_readln(bufferevent_get_input(bev), NULL,
	    EVBUFFER_EOL_LF)) != NULL) {
		remote_parse_line(rc, line);
		free(line);
	}
}

/*
 * Set up a new pane in a remote session. It gets a pty, because much of tmux
 * expects one, but no process: we hold the other end open ourselves. Unless
 * this pane is to match one which already exists, ask the remote to create it.
 */
int
remote_spawn_pane(struct spawn_context *sc, struct window_pane *wp,
    struct winsize *ws, char **cause)
{
	struct session		*s = sc->s;
	struct window		*w = sc->wl->window;
	struct remote_host	*rh = s->remote;
	struct remote_conn	*rc = remote_primary(rh);
	struct termios		 tio;
	const char		*type;
	u_int			 size;

	if (sc->flags & SPAWN_RESPAWN) {
		xasprintf(cause, "can't respawn a remote pane");
		return (-1);
	}
	if (!rh->mirroring && rc == NULL) {
		xasprintf(cause, "%s is not connected", rh->name);
		return (-1);
	}
	if (!rh->mirroring && sc->lc != NULL &&
	    (sc->wp0 == NULL || sc->wp0->remote != rh ||
	    sc->wp0->remote_pane == UINT_MAX)) {
		xasprintf(cause, "pane is not ready");
		return (-1);
	}

	if (openpty(&wp->fd, &wp->remote_tty, wp->tty, NULL, ws) != 0) {
		xasprintf(cause, "openpty failed: %s", strerror(errno));
		wp->fd = wp->remote_tty = -1;
		return (-1);
	}
	fcntl(wp->fd, F_SETFD, FD_CLOEXEC);
	fcntl(wp->remote_tty, F_SETFD, FD_CLOEXEC);
	if (tcgetattr(wp->remote_tty, &tio) == 0) {
		cfmakeraw(&tio);
		tcsetattr(wp->remote_tty, TCSANOW, &tio);
	}
	wp->pid = -1;
	wp->flags |= PANE_REMOTE;
	wp->remote = rh;
	wp->remote_pane = UINT_MAX;

	if (sc->lc == NULL) {
		w->remote = rh;
		w->remote_window = UINT_MAX;
		w->remote_session = s->remote_id;
	}
	if (rh->mirroring)
		return (0);

	/*
	 * These use the primary connection so that the reply comes before that
	 * of any later refresh, which would otherwise see an unknown window.
	 */
	if (sc->lc == NULL) {
		remote_send(rc, REPLY_NEWWINDOW, w->id, "new-window -P -F "
		    "'#{window_id} #{pane_id} #{window_name}' -t '$%u:'",
		    s->remote_id);
		return (0);
	}
	if (sc->lc->parent != NULL &&
	    sc->lc->parent->type == LAYOUT_LEFTRIGHT) {
		type = "-h";
		size = sc->lc->sx;
	} else {
		type = "-v";
		size = sc->lc->sy;
	}
	remote_send(rc, REPLY_SPLIT, wp->id,
	    "split-window -P -F '#{pane_id}' %s%s%s -l %u -t %%%u", type,
	    (sc->flags & SPAWN_BEFORE) ? " -b" : "",
	    (sc->flags & SPAWN_FULLSIZE) ? " -f" : "", size,
	    sc->wp0->remote_pane);
	return (0);
}

/*
 * The user is killing a pane, window or session, so kill it on the remote. It
 * is then closed here when the remote says it has gone. These return 1 if this
 * has been done, 0 if it should be killed locally or -1 on error.
 */
static int
remote_kill(struct remote_host *rh, const char *cmd, char type, u_int id,
    char **cause)
{
	struct remote_conn	*rc;

	if (rh == NULL || id == UINT_MAX)
		return (0);
	if ((rc = remote_primary(rh)) == NULL) {
		xasprintf(cause, "%s is not connected", rh->name);
		return (-1);
	}
	remote_send(rc, REPLY_IGNORE, 0, "%s -t '%c%u'", cmd, type, id);
	return (1);
}

int
remote_kill_pane(struct window_pane *wp, char **cause)
{
	int	result;

	result = remote_kill(wp->remote, "kill-pane", '%', wp->remote_pane,
	    cause);

	/* If moved out of its window, layout changes won't remove it. */
	if (result == 1 && wp->window->remote != wp->remote)
		return (0);
	return (result);
}

int
remote_kill_window(struct window *w, char **cause)
{
	return (remote_kill(w->remote, "kill-window", '@', w->remote_window,
	    cause));
}

int
remote_kill_session(struct session *s, char **cause)
{
	return (remote_kill(s->remote, "kill-session", '$', s->remote_id,
	    cause));
}

/*
 * A local window is changing size. Tell the remote, which will send the new
 * layout. If there is no connection now, it is sent when there is.
 */
void
remote_window_resize(struct window *w, u_int sx, u_int sy)
{
	struct remote_host	*rh = w->remote;
	struct remote_conn	*rc;

	if (sx == 0 || sy == 0 || (w->remote_sx == sx && w->remote_sy == sy))
		return;
	w->remote_sx = sx;
	w->remote_sy = sy;

	/* The size belongs to the client, so use the right connection. */
	rc = remote_find_conn(rh, w->remote_session);
	if (rc != NULL && rc->state == REMOTE_READY)
		remote_send(rc, REPLY_IGNORE, 0, "refresh-client -C %ux%u", sx,
		    sy);
}

/* Send bytes to a pane exactly as they are. */
static void
remote_send_bytes(struct remote_conn *rc, u_int pane, const u_char *buf,
    size_t len)
{
	char	*hex, *p;
	size_t	 i;

	if (len == 0)
		return;
	p = hex = xmalloc(len * 3 + 1);
	for (i = 0; i < len; i++)
		p += xsnprintf(p, 4, " %02x", buf[i]);
	remote_send(rc, REPLY_IGNORE, 0, "send-keys -t %%%u -H%s", pane, hex);
	free(hex);
}

/*
 * Paste into a remote pane using the remote's own paste buffer, so it decides
 * whether the application wants bracketed paste. The content is octal escaped
 * so contains nothing special to tmux or to the shell.
 */
void
remote_paste_block(struct window_pane *wp, const u_char *data, size_t len,
    int bracket)
{
	struct remote_conn	*rc = remote_pane_conn(wp);
	struct evbuffer		*evb;
	size_t			 i;
	u_int			 id = wp->remote_pane;

	if (len == 0 || wp->remote == NULL)
		return;
	if (rc == NULL || id == UINT_MAX) {
		remote_message(wp->remote, "not connected, paste ignored");
		return;
	}
	if (len > REMOTE_PASTE_MAX) {
		remote_message(wp->remote, "paste too large, ignored");
		return;
	}

	evb = evbuffer_new();
	if (evb == NULL)
		fatalx("out of memory");
	for (i = 0; i < len; i++) {
		if (i % REMOTE_PASTE_CHUNK == 0)
			evbuffer_add(evb, " ", 1);
		evbuffer_add_printf(evb, "\\\\0%03o", data[i]);
	}
	evbuffer_add(evb, "", 1);
	remote_send(rc, REPLY_IGNORE, 0, "run-shell 'printf %%b%s | "
	    "tmux load-buffer -b __rmpaste_%u - && "
	    "tmux paste-buffer -r%s -d -b __rmpaste_%u -t %%%u'",
	    (char *)EVBUFFER_DATA(evb), id, bracket ? "p" : "", id, id);
	evbuffer_free(evb);
}

/*
 * Pasted content for a proxy pane from window_pane_paste(). Between bracketed
 * paste markers it is accumulated and sent as one block at the end (see
 * remote_send_key), otherwise there is no end so send it as if typed.
 */
void
remote_paste_input(struct window_pane *wp, const char *buf, size_t len)
{
	struct remote_conn	*rc;

	if (wp->remote_paste != NULL) {
		evbuffer_add(wp->remote_paste, buf, len);
		return;
	}
	rc = remote_pane_conn(wp);
	if (rc != NULL && wp->remote_pane != UINT_MAX)
		remote_send_bytes(rc, wp->remote_pane, (const u_char *)buf, len);
}

/*
 * Send a key or mouse event to a remote pane. Text and mouse events are sent
 * as bytes; other keys by name so the remote encodes them according to the
 * application's modes.
 */
void
remote_send_key(struct window_pane *wp, key_code key, struct mouse_event *m)
{
	struct remote_conn	*rc = remote_pane_conn(wp);
	struct screen		*s = wp->screen;
	struct utf8_data	 ud;
	const char		*name, *buf;
	char			*escaped;
	size_t			 len;
	u_int			 x, y, id = wp->remote_pane;
	u_char			 ch;

	if ((key & KEYC_MASK_KEY) == KEYC_PASTE_START) {
		if (wp->remote_paste == NULL)
			wp->remote_paste = evbuffer_new();
		return;
	}
	if ((key & KEYC_MASK_KEY) == KEYC_PASTE_END) {
		if (wp->remote_paste != NULL) {
			remote_paste_block(wp, EVBUFFER_DATA(wp->remote_paste),
			    EVBUFFER_LENGTH(wp->remote_paste), 1);
			evbuffer_free(wp->remote_paste);
			wp->remote_paste = NULL;
		}
		return;
	}

	if (rc == NULL) {
		if (!KEYC_IS_MOUSE(key) && wp->remote != NULL)
			remote_message(wp->remote,
			    "not connected, input ignored");
		return;
	}
	if (id == UINT_MAX)
		return; /* not created yet */

	if (KEYC_IS_MOUSE(key)) {
		/* The mouse mode is mirrored from the application's output. */
		if (m == NULL || m->ignore || (s->mode & ALL_MOUSE_MODES) == 0)
			return;
		if (cmd_mouse_at(wp, m, &x, &y, 0) != 0)
			return;
		if (input_key_get_mouse(s, m, x, y, &buf, &len))
			remote_send_bytes(rc, id, (const u_char *)buf, len);
		return;
	}

	/* Flags say how the key arrived, only modifiers change what it is. */
	key &= ~KEYC_MASK_FLAGS;
	if ((key & KEYC_MASK_MODIFIERS) == 0) {
		if (key >= 0x20 && key <= 0x7f) {
			ch = key;
			remote_send_bytes(rc, id, &ch, 1);
			return;
		}
		if (KEYC_IS_UNICODE(key)) {
			utf8_to_data(key, &ud);
			remote_send_bytes(rc, id, ud.data, ud.size);
			return;
		}
	}
	name = key_string_lookup_key(key, 0);
	if (name == NULL || *name == '\0')
		return;
	escaped = args_escape(name);
	remote_send(rc, REPLY_IGNORE, 0, "send-keys -t %%%u %s", id, escaped);
	free(escaped);
}

void
remote_open(struct remote_host *rh, const char *target, struct cmdq_item *item)
{
	struct session	*s;
	struct client	*tc;

	RB_FOREACH(s, sessions, &sessions) {
		if (s->remote == rh && (target == NULL ||
		    strcmp(s->remote_session, target) == 0))
			break;
	}
	if (s == NULL) {
		if (target == NULL)
			cmdq_error(item, "no sessions on remote %s", rh->name);
		else
			cmdq_error(item, "session not found: %s/%s", rh->name,
			    target);
		return;
	}
	if ((tc = cmdq_get_target_client(item)) == NULL) {
		cmdq_error(item, "no client");
		return;
	}
	server_client_set_session(tc, s);
}
