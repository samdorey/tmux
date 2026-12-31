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

#ifndef REMOTE_H
#define REMOTE_H

#include "tmux.h"

/* Remote host connection states. */
enum remote_state {
	REMOTE_DISCONNECTED,
	REMOTE_CONNECTING,
	REMOTE_READY,
	REMOTE_RETRYING,	/* link lost, reconnecting automatically */
	REMOTE_FAILED
};

/* A window in the remote tree. */
struct remote_window {
	u_int				 id;
	int				 active;
	char				*name;
	char				*layout;	/* #{window_layout} */
	char				*visible;	/* layout if zoomed */
	TAILQ_ENTRY(remote_window)	 entry;
};
TAILQ_HEAD(remote_windows, remote_window);

/* A session in the remote tree. */
struct remote_session {
	u_int				 id;
	char				*name;
	struct remote_windows		 windows;
	TAILQ_ENTRY(remote_session)	 entry;
};
TAILQ_HEAD(remote_sessions, remote_session);

/* What to do with the reply to a command sent to the remote. */
enum remote_reply {
	REPLY_IGNORE,
	REPLY_WHOAMI,		/* session this connection is attached to */
	REPLY_SESSIONS,
	REPLY_WINDOWS,
	REPLY_NEWWINDOW,	/* id is the local window */
	REPLY_SPLIT,		/* id is the local pane */
	REPLY_STATE,		/* id is the remote pane */
	REPLY_SAVED,		/* id is the remote pane */
	REPLY_CAPTURE,		/* id is the remote pane */
	REPLY_ZOOM		/* id is the local window */
};

/* A command awaiting its reply. Replies arrive in order. */
struct remote_cmd {
	enum remote_reply		 type;
	u_int				 id;
	TAILQ_ENTRY(remote_cmd)		 entry;
};
TAILQ_HEAD(remote_cmds, remote_cmd);

struct remote_host;

/*
 * A single control-mode connection. There is one per remote session (control
 * mode only streams %output for the session its client is attached to), all
 * multiplexed over the host's shared SSH ControlMaster.
 */
struct remote_conn {
	struct remote_host		*rh;
	u_int				 session;	/* remote $id */
	int				 primary;	/* drives discovery */
	int				 exited;	/* %exit was received */

	struct job			*job;
	enum remote_state		 state;

	struct remote_cmds		 cmds;		/* awaiting replies */

	int				 in_block;	/* in %begin/%end */
	int				 block_ours;	/* reply to our command */
	char				*block_guard;	/* "time number flags" */
	char				**lines;
	u_int				 nlines;

	char				*pane_state;	/* last REPLY_STATE */
	struct evbuffer			*pane_saved;	/* last REPLY_SAVED */

	TAILQ_ENTRY(remote_conn)	 entry;
};
TAILQ_HEAD(remote_conns, remote_conn);

/* A remote host definition. */
struct remote_host {
	char				*name;
	char				*ssh_target;
	char				*tmux_target;	/* optional -t arg */

	enum remote_state		 state;
	char				*error;

	struct remote_conns		 conns;
	struct remote_sessions		 sessions;

	int				 mounted;	/* tree has been built */
	int				 mirroring;	/* creating panes to match
							   the remote */
	int				 discovering;
	int				 rediscover;
	struct event			 refresh_timer;
	struct event			 retry_timer;
	u_int				 retries;

	TAILQ_ENTRY(remote_host)	 entry;
};
TAILQ_HEAD(remote_hosts, remote_host);

/* Global list of remotes. */
extern struct remote_hosts remote_hosts;

/* remote.c */
void			 remote_init(void);
struct remote_host	*remote_add(const char *, const char *, const char *);
void			 remote_remove(struct remote_host *);
struct remote_host	*remote_find(const char *);
void			 remote_connect(struct remote_host *,
			     struct cmdq_item *);
void			 remote_connect_control(struct remote_host *);
void			 remote_refresh(struct remote_host *);
void			 remote_open(struct remote_host *, const char *,
			     struct cmdq_item *);
void			 remote_send_key(struct window_pane *, key_code,
			     struct mouse_event *);
void			 remote_paste_input(struct window_pane *, const char *,
			     size_t);
void			 remote_paste_block(struct window_pane *, const u_char *,
			     size_t, int);
int			 remote_spawn_pane(struct spawn_context *,
			     struct window_pane *, struct winsize *, char **);
int			 remote_kill_pane(struct window_pane *, char **);
int			 remote_kill_window(struct window *, char **);
int			 remote_kill_session(struct session *, char **);
void			 remote_window_resize(struct window *, u_int, u_int);
void			 remote_zoom_changed(struct window *);

#endif /* REMOTE_H */
