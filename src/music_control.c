/*
 * music_control.c - media control via the playerctl CLI (MPRIS over D-Bus).
 *
 * Design rules
 *   - playerctl is started with fork + execve and an argument array.
 *     No shell is ever involved, so no input can be interpreted as a command.
 *   - The player name is validated and passed as ONE argument ("--player=NAME"),
 *     so it can never be read as a separate option.
 *   - The child gets a minimal, explicit environment. The D-Bus session
 *     address is derived from the real uid (standard systemd user layout:
 *     /run/user/<uid>/bus), which is what makes this work from an SSH
 *     session that has no desktop environment attached.
 *   - Every call has a hard timeout; a hung playerctl is killed.
 *   - Text coming back from players is untrusted: control characters are
 *     replaced so a song title can't inject terminal escape sequences.
 *   - The module is stateless. When the caller passes player == NULL, the
 *     player is chosen on every call: first Playing, else first Paused,
 *     else MC_ERR_NO_PLAYER. Pinning/stickiness belongs to the layer above.
 *
 * Notes for the caller
 *   - Open your own file descriptors with O_CLOEXEC so they are not
 *     inherited by playerctl.
 *   - Don't call setlocale(): mc_get_volume()/mc_get_position() parse numbers
 *     with strtod(), which must see the "C" locale.
 *   - Don't set SIGCHLD to SIG_IGN: waitpid() needs to reap the child.
 *   - Error detection for "no player" relies on playerctl's message text
 *     (best effort). Verify against your installed version.
 *
 * Build: cc -std=c11 -Wall -Wextra -c music_control.c
 */
#define _GNU_SOURCE

#include "music_control.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MC_PLAYERCTL_PATH
#define MC_PLAYERCTL_PATH "/usr/bin/playerctl"
#endif

#ifndef MC_TIMEOUT_MS
#define MC_TIMEOUT_MS 2000
#endif

#define MC_ERRBUF_LEN 256 /* how much of playerctl's stderr we keep */
#define MC_MAX_ARGS 4     /* max arguments after the optional --player */
#define MC_STATES_LEN 2048

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int is_alnum_ascii(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
}

/* NULL is valid and means "default player". */
static int valid_player(const char *p)
{
    size_t n;

    if (p == NULL)
        return 1;
    n = strnlen(p, MC_MAX_PLAYER_LEN + 1);
    if (n == 0 || n > MC_MAX_PLAYER_LEN)
        return 0;
    if (!is_alnum_ascii(p[0]))
        return 0;
    for (size_t i = 1; i < n; i++)
    {
        char c = p[i];
        if (!is_alnum_ascii(c) && c != '.' && c != '_' && c != '-')
            return 0;
    }
    return 1;
}

/* Append up to `n` bytes into buf (capacity `cap`, including the NUL).
 * Extra bytes are dropped; the buffer stays NUL-terminated. */
static void append_capped(char *buf, size_t cap, size_t *len,
                          const char *data, size_t n)
{
    size_t room;

    if (cap == 0)
        return;
    room = cap - 1 - *len;
    if (n > room)
        n = room;
    memcpy(buf + *len, data, n);
    *len += n;
    buf[*len] = '\0';
}

/* Trim trailing whitespace and replace control characters with spaces.
 * Newlines survive only when keep_newlines is set (used for lists). */
static void clean_text(char *s, int keep_newlines)
{
    size_t n = strlen(s);

    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' '))
        s[--n] = '\0';
    for (size_t i = 0; i < n; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n' && keep_newlines)
            continue;
        if (c < 0x20 || c == 0x7f)
            s[i] = ' ';
    }
}

/* Drop a UTF-8 sequence that was cut in half by truncation. */
static void utf8_trim(char *s)
{
    size_t n = strlen(s), i = n, need;
    unsigned char lead;

    while (i > 0 && ((unsigned char)s[i - 1] & 0xC0) == 0x80)
        i--;
    if (i == 0)
        return;
    lead = (unsigned char)s[i - 1];
    need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3
                          : lead >= 0xC0   ? 2
                                           : 1;
    if (n - (i - 1) < need)
        s[i - 1] = '\0';
}

/* Copy src into a fixed field (NULL = empty), truncating safely. */
static void fill_field(char *dst, size_t cap, const char *src)
{
    size_t n = src ? strlen(src) : 0;

    if (n > cap - 1)
        n = cap - 1;
    if (n)
        memcpy(dst, src, n);
    dst[n] = '\0';
    utf8_trim(dst);
    clean_text(dst, 0);
}

/* ------------------------------------------------------------------ */
/* The one place that runs playerctl                                   */
/* ------------------------------------------------------------------ */

/*
 * Runs: playerctl [--player=NAME] <args...>
 *   args   NULL-terminated list, at most MC_MAX_ARGS entries.
 *   out    receives stdout (truncated to out_len-1); may be NULL to discard.
 */
static mc_status run_playerctl(const char *player, const char *const *args,
                               char *out, size_t out_len)
{
    char scratch[1];
    char player_arg[MC_MAX_PLAYER_LEN + 16];
    char errbuf[MC_ERRBUF_LEN];
    char xdg_env[64];
    char bus_env[96];
    static char path_env[] = "PATH=/usr/bin:/bin";
    static char lang_env[] = "LC_ALL=C";
    char *envp[] = {xdg_env, bus_env, path_env, lang_env, NULL};
    char *argv[MC_MAX_ARGS + 3]; /* program, --player, args..., NULL */
    int argc = 0;
    int out_pipe[2], err_pipe[2];
    pid_t pid;
    struct pollfd pfd[2];
    size_t out_n = 0, err_n = 0;
    int live = 2, timed_out = 0, sys_err = 0;
    int64_t deadline;
    int wst = 0;

    if (!valid_player(player))
        return MC_ERR_INVALID_ARG;

    if (out == NULL)
    {
        out = scratch;
        out_len = sizeof scratch;
    }
    out[0] = '\0';
    errbuf[0] = '\0';

    /* Build argv before fork: the child must only call async-signal-safe
     * functions, so no allocation or formatting after fork. */
    argv[argc++] = (char *)MC_PLAYERCTL_PATH;
    if (player != NULL)
    {
        snprintf(player_arg, sizeof player_arg, "--player=%s", player);
        argv[argc++] = player_arg;
    }
    for (int i = 0; args[i] != NULL; i++)
    {
        if (i >= MC_MAX_ARGS)
            return MC_ERR_INVALID_ARG;
        argv[argc++] = (char *)args[i];
    }
    argv[argc] = NULL;

    snprintf(xdg_env, sizeof xdg_env, "XDG_RUNTIME_DIR=/run/user/%lu",
             (unsigned long)getuid());
    snprintf(bus_env, sizeof bus_env,
             "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/%lu/bus",
             (unsigned long)getuid());

    if (pipe2(out_pipe, O_CLOEXEC) != 0)
        return MC_ERR_SYSTEM;
    if (pipe2(err_pipe, O_CLOEXEC) != 0)
    {
        close(out_pipe[0]);
        close(out_pipe[1]);
        return MC_ERR_SYSTEM;
    }

    pid = fork();
    if (pid < 0)
    {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        return MC_ERR_SYSTEM;
    }
    if (pid == 0)
    {
        int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);

        if (devnull < 0 || dup2(devnull, STDIN_FILENO) < 0 ||
            dup2(out_pipe[1], STDOUT_FILENO) < 0 ||
            dup2(err_pipe[1], STDERR_FILENO) < 0)
            _exit(127);
        signal(SIGPIPE, SIG_DFL);
        execve(MC_PLAYERCTL_PATH, argv, envp);
        _exit(127); /* exec failed */
    }

    close(out_pipe[1]);
    close(err_pipe[1]);
    pfd[0].fd = out_pipe[0];
    pfd[0].events = POLLIN;
    pfd[1].fd = err_pipe[0];
    pfd[1].events = POLLIN;

    deadline = now_ms() + MC_TIMEOUT_MS;
    while (live > 0)
    {
        int64_t left = deadline - now_ms();
        int r;

        if (left <= 0)
        {
            timed_out = 1;
            break;
        }
        r = poll(pfd, 2, (int)left);
        if (r < 0)
        {
            if (errno == EINTR)
                continue;
            sys_err = 1;
            break;
        }
        if (r == 0)
        {
            timed_out = 1;
            break;
        }
        for (int i = 0; i < 2; i++)
        {
            char tmp[256];
            ssize_t n;

            if (pfd[i].fd < 0 ||
                !(pfd[i].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            n = read(pfd[i].fd, tmp, sizeof tmp);
            if (n > 0)
            {
                if (i == 0)
                    append_capped(out, out_len, &out_n, tmp, (size_t)n);
                else
                    append_capped(errbuf, sizeof errbuf, &err_n, tmp, (size_t)n);
            }
            else if (n == 0 || (errno != EINTR && errno != EAGAIN))
            {
                close(pfd[i].fd);
                pfd[i].fd = -1;
                live--;
            }
        }
    }

    for (int i = 0; i < 2; i++)
        if (pfd[i].fd >= 0)
            close(pfd[i].fd);

    if (timed_out || sys_err)
        kill(pid, SIGKILL);
    while (waitpid(pid, &wst, 0) < 0)
    {
        if (errno != EINTR)
            return MC_ERR_SYSTEM;
    }

    if (timed_out)
        return MC_ERR_TIMEOUT;
    if (sys_err)
        return MC_ERR_SYSTEM;
    if (!WIFEXITED(wst))
        return MC_ERR_BACKEND;
    if (WEXITSTATUS(wst) == 0)
        return MC_OK;
    if (WEXITSTATUS(wst) == 1 && strstr(errbuf, "No player") != NULL)
        return MC_ERR_NO_PLAYER;
    return MC_ERR_BACKEND; /* includes 127: playerctl could not be executed */
}

/* ------------------------------------------------------------------ */
/* Discovery and player selection                                      */
/* ------------------------------------------------------------------ */

mc_status mc_list_players(char *out, size_t out_len)
{
    const char *args[] = {"--list-all", NULL};
    mc_status s;

    if (out == NULL || out_len == 0)
        return MC_ERR_INVALID_ARG;
    out[0] = '\0';
    s = run_playerctl(NULL, args, out, out_len);
    if (s == MC_ERR_NO_PLAYER)
    { /* nothing running is an empty list, not an error */
        out[0] = '\0';
        return MC_OK;
    }
    if (s == MC_OK)
        clean_text(out, 1);
    else
        out[0] = '\0';
    return s;
}

/* One spawn: "<instance> <Status>" for every player on the bus. */
mc_status mc_list_states(char *out, size_t out_len)
{
    const char *args[] = {"--all-players", "metadata", "--format",
                          "{{playerInstance}} {{status}}", NULL};
    mc_status s;

    if (out == NULL || out_len == 0)
        return MC_ERR_INVALID_ARG;
    out[0] = '\0';
    s = run_playerctl(NULL, args, out, out_len);
    if (s == MC_ERR_NO_PLAYER)
    {
        out[0] = '\0';
        return MC_OK;
    }
    if (s == MC_OK)
        clean_text(out, 1);
    else
        out[0] = '\0';
    return s;
}

/* Policy: first Playing, else first Paused. Names are re-validated because
 * they come from outside and are about to be used as --player=NAME. */
static mc_status pick_player(const char *states, char *out)
{
    char paused[MC_MAX_PLAYER_LEN + 1];
    const char *p = states;

    paused[0] = '\0';
    while (*p)
    {
        const char *eol = strchr(p, '\n');
        size_t linelen = eol ? (size_t)(eol - p) : strlen(p);
        const char *sp = linelen ? memrchr(p, ' ', linelen) : NULL;

        if (sp != NULL)
        {
            size_t nlen = (size_t)(sp - p);
            const char *st = sp + 1;
            size_t slen = linelen - nlen - 1;

            if (nlen > 0 && nlen <= MC_MAX_PLAYER_LEN)
            {
                char name[MC_MAX_PLAYER_LEN + 1];

                memcpy(name, p, nlen);
                name[nlen] = '\0';
                if (valid_player(name))
                {
                    if (slen == 7 && memcmp(st, "Playing", 7) == 0)
                    {
                        strcpy(out, name);
                        return MC_OK;
                    }
                    if (slen == 6 && memcmp(st, "Paused", 6) == 0 &&
                        paused[0] == '\0')
                        strcpy(paused, name);
                }
            }
        }
        p = eol ? eol + 1 : p + linelen;
    }
    if (paused[0] != '\0')
    {
        strcpy(out, paused);
        return MC_OK;
    }
    return MC_ERR_NO_PLAYER;
}

mc_status mc_select_player(char *out, size_t out_len)
{
    char states[MC_STATES_LEN];
    mc_status s;

    if (out == NULL || out_len < MC_MAX_PLAYER_LEN + 1)
        return MC_ERR_INVALID_ARG;
    out[0] = '\0';
    s = mc_list_states(states, sizeof states);
    if (s != MC_OK)
        return s;
    return pick_player(states, out);
}

/* If the caller named a player, use it as-is (run_playerctl validates it).
 * Otherwise select one into `buf` and point *target at it. */
static mc_status resolve_player(const char *player, char *buf, size_t cap,
                                const char **target)
{
    mc_status s;

    if (player != NULL)
    {
        *target = player;
        return MC_OK;
    }
    s = mc_select_player(buf, cap);
    if (s == MC_OK)
        *target = buf;
    return s;
}

/* Resolve, then run. `out` may be NULL. */
static mc_status run_resolved(const char *player, const char *const *args,
                              char *out, size_t out_len)
{
    char sel[MC_MAX_PLAYER_LEN + 1];
    const char *target;
    mc_status s = resolve_player(player, sel, sizeof sel, &target);

    if (s != MC_OK)
    {
        if (out != NULL && out_len > 0)
            out[0] = '\0';
        return s;
    }
    return run_playerctl(target, args, out, out_len);
}

/* ------------------------------------------------------------------ */
/* Transport controls                                                  */
/* ------------------------------------------------------------------ */

static mc_status simple_command(const char *player, const char *cmd)
{
    const char *args[] = {cmd, NULL};

    return run_resolved(player, args, NULL, 0);
}

mc_status mc_play(const char *player) { return simple_command(player, "play"); }
mc_status mc_pause(const char *player) { return simple_command(player, "pause"); }
mc_status mc_play_pause(const char *player) { return simple_command(player, "play-pause"); }
mc_status mc_stop(const char *player) { return simple_command(player, "stop"); }
mc_status mc_next(const char *player) { return simple_command(player, "next"); }
mc_status mc_previous(const char *player) { return simple_command(player, "previous"); }

/* ------------------------------------------------------------------ */
/* Queries                                                             */
/* ------------------------------------------------------------------ */

mc_status mc_get_status(const char *player, char *out, size_t out_len)
{
    const char *args[] = {"status", NULL};
    mc_status s;

    if (out == NULL || out_len == 0)
        return MC_ERR_INVALID_ARG;
    out[0] = '\0';
    s = run_resolved(player, args, out, out_len);
    if (s == MC_OK)
        clean_text(out, 0);
    else
        out[0] = '\0';
    return s;
}

mc_status mc_now_playing(const char *player, char *out, size_t out_len)
{
    /* The format string is a constant: it never comes from the caller. */
    const char *args[] = {"metadata", "--format", "{{artist}} - {{title}}", NULL};
    mc_status s;

    if (out == NULL || out_len == 0)
        return MC_ERR_INVALID_ARG;
    out[0] = '\0';
    s = run_resolved(player, args, out, out_len);
    if (s == MC_OK)
        clean_text(out, 0);
    else
        out[0] = '\0';
    return s;
}

/* Artist, title and album in one spawn, separated by the ASCII unit
 * separator (0x1f), which cannot be mistaken for text. */
mc_status mc_get_metadata(const char *player, mc_metadata *m)
{
    const char *args[] = {"metadata", "--format",
                          "{{artist}}\x1f{{title}}\x1f{{album}}", NULL};
    char buf[1024];
    char *parts[3] = {buf, NULL, NULL};
    char *p = buf;
    mc_status s;

    if (m == NULL)
        return MC_ERR_INVALID_ARG;
    m->artist[0] = m->title[0] = m->album[0] = '\0';

    s = run_resolved(player, args, buf, sizeof buf);
    if (s != MC_OK)
        return s;

    for (int i = 1; i < 3; i++)
    {
        char *d = strchr(p, 0x1f);

        if (d == NULL)
            break;
        *d = '\0';
        parts[i] = d + 1;
        p = d + 1;
    }
    fill_field(m->artist, sizeof m->artist, parts[0]);
    fill_field(m->title, sizeof m->title, parts[1]);
    fill_field(m->album, sizeof m->album, parts[2]);
    return MC_OK;
}

/* ------------------------------------------------------------------ */
/* Volume                                                              */
/* ------------------------------------------------------------------ */

mc_status mc_set_volume(const char *player, double level)
{
    char level_str[16];
    const char *args[] = {"volume", level_str, NULL};

    /* Written so that NaN is rejected too (all comparisons with NaN fail). */
    if (!(level >= 0.0 && level <= 1.0))
        return MC_ERR_INVALID_ARG;
    snprintf(level_str, sizeof level_str, "%.2f", level);
    return run_resolved(player, args, NULL, 0);
}

mc_status mc_get_volume(const char *player, double *level)
{
    const char *args[] = {"volume", NULL};
    char buf[32];
    char *end;
    double v;
    mc_status s;

    if (level == NULL)
        return MC_ERR_INVALID_ARG;
    s = run_resolved(player, args, buf, sizeof buf);
    if (s != MC_OK)
        return s;

    errno = 0;
    v = strtod(buf, &end);
    if (end == buf || errno != 0 || !(v >= 0.0 && v <= 10.0))
        return MC_ERR_BACKEND;
    *level = v;
    return MC_OK;
}

/* ------------------------------------------------------------------ */
/* Position                                                            */
/* ------------------------------------------------------------------ */

#define MC_MAX_SECONDS 1000000.0

mc_status mc_get_position(const char *player, double *seconds)
{
    const char *args[] = {"position", NULL};
    char buf[32];
    char *end;
    double v;
    mc_status s;

    if (seconds == NULL)
        return MC_ERR_INVALID_ARG;
    s = run_resolved(player, args, buf, sizeof buf);
    if (s != MC_OK)
        return s;

    errno = 0;
    v = strtod(buf, &end);
    if (end == buf || errno != 0 || !(v >= 0.0 && v <= MC_MAX_SECONDS))
        return MC_ERR_BACKEND;
    *seconds = v;
    return MC_OK;
}

mc_status mc_set_position(const char *player, double seconds)
{
    char arg[32];
    const char *args[] = {"position", arg, NULL};

    if (!(seconds >= 0.0 && seconds <= MC_MAX_SECONDS))
        return MC_ERR_INVALID_ARG;
    snprintf(arg, sizeof arg, "%.2f", seconds);
    return run_resolved(player, args, NULL, 0);
}

/* playerctl syntax: "5.00+" forward, "5.00-" backward. */
mc_status mc_seek(const char *player, double offset_seconds)
{
    char arg[32];
    const char *args[] = {"position", arg, NULL};
    double mag = offset_seconds < 0 ? -offset_seconds : offset_seconds;

    if (!(mag <= MC_MAX_SECONDS)) /* also rejects NaN */
        return MC_ERR_INVALID_ARG;
    snprintf(arg, sizeof arg, "%.2f%c", mag, offset_seconds < 0 ? '-' : '+');
    return run_resolved(player, args, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* Modes                                                               */
/* ------------------------------------------------------------------ */

mc_status mc_set_shuffle(const char *player, int on)
{
    const char *args[] = {"shuffle", on ? "On" : "Off", NULL};

    return run_resolved(player, args, NULL, 0);
}

mc_status mc_set_loop(const char *player, mc_loop mode)
{
    const char *name;
    const char *args[3];

    switch (mode)
    {
    case MC_LOOP_NONE:
        name = "None";
        break;
    case MC_LOOP_TRACK:
        name = "Track";
        break;
    case MC_LOOP_PLAYLIST:
        name = "Playlist";
        break;
    default:
        return MC_ERR_INVALID_ARG;
    }
    args[0] = "loop";
    args[1] = name;
    args[2] = NULL;
    return run_resolved(player, args, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* Status names                                                        */
/* ------------------------------------------------------------------ */

const char *mc_status_name(mc_status s)
{
    switch (s)
    {
    case MC_OK:
        return "OK";
    case MC_ERR_INVALID_ARG:
        return "INVALID_ARG";
    case MC_ERR_NO_PLAYER:
        return "NO_PLAYER";
    case MC_ERR_TIMEOUT:
        return "TIMEOUT";
    case MC_ERR_BACKEND:
        return "BACKEND";
    case MC_ERR_SYSTEM:
        return "SYSTEM";
    }
    return "UNKNOWN";
}