/*
 * musicctl - one-shot CLI over music_control.
 *
 *   musicctl [-p PLAYER] <command> [args]
 *
 * Every invocation prints exactly one JSON object on stdout.
 * Exit codes: 0 ok, 1 runtime error, 2 usage error.
 * Without -p, the player is auto-selected (Playing, else Paused) and
 * reported in the "player" field.
 */
#define _GNU_SOURCE

#include "music_control.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static void json_str(const char *s)
{
    putchar('"');
    for (; *s; s++)
    {
        unsigned char c = (unsigned char)*s;

        if (c == '"')
            fputs("\\\"", stdout);
        else if (c == '\\')
            fputs("\\\\", stdout);
        else if (c < 0x20 || c == 0x7f)
            printf("\\u%04x", c);
        else
            putchar(c);
    }
    putchar('"');
}

static const char *status_message(mc_status s)
{
    switch (s)
    {
    case MC_OK:
        return "ok";
    case MC_ERR_INVALID_ARG:
        return "invalid argument";
    case MC_ERR_NO_PLAYER:
        return "no player is playing or paused";
    case MC_ERR_TIMEOUT:
        return "playerctl timed out";
    case MC_ERR_BACKEND:
        return "playerctl failed";
    case MC_ERR_SYSTEM:
        return "system error";
    }
    return "unknown error";
}

static int fail(mc_status s)
{
    printf("{\"ok\":false,\"error\":\"%s\",\"message\":", mc_status_name(s));
    json_str(status_message(s));
    puts("}");
    return 1;
}

static int usage(const char *why)
{
    printf("{\"ok\":false,\"error\":\"USAGE\",\"message\":");
    json_str(why);
    puts("}");
    fputs("usage: musicctl [-p PLAYER] <command> [args]\n"
          "  play | pause | toggle | stop | next | prev\n"
          "  status | now | players | select\n"
          "  volume [N | +N | -N]      (percent)\n"
          "  seek <+N | -N>            (seconds, relative)\n"
          "  position [N]              (seconds, absolute)\n"
          "  shuffle on|off\n"
          "  loop none|track|playlist\n",
          stderr);
    return 2;
}

static void begin(const char *cmd, const char *player)
{
    printf("{\"ok\":true,\"cmd\":");
    json_str(cmd);
    if (player != NULL)
    {
        printf(",\"player\":");
        json_str(player);
    }
}

static int parse_num(const char *s, double *v)
{
    char *end;

    errno = 0;
    *v = strtod(s, &end);
    return end != s && *end == '\0' && errno == 0 && *v == *v &&
           *v > -1e9 && *v < 1e9;
}

static int cmd_players(void)
{
    char states[2048], sel[MC_MAX_PLAYER_LEN + 1];
    mc_status s = mc_list_states(states, sizeof states);
    const char *p = states;
    int first = 1;

    if (s != MC_OK)
        return fail(s);
    begin("players", NULL);
    printf(",\"selected\":");
    if (mc_select_player(sel, sizeof sel) == MC_OK)
        json_str(sel);
    else
        fputs("null", stdout);
    printf(",\"players\":[");
    while (*p)
    {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        const char *sp = len ? memrchr(p, ' ', len) : NULL;

        if (sp != NULL && sp > p)
        {
            char name[MC_MAX_PLAYER_LEN + 1], st[32];
            size_t nlen = (size_t)(sp - p), slen = len - nlen - 1;

            if (nlen <= MC_MAX_PLAYER_LEN && slen < sizeof st)
            {
                memcpy(name, p, nlen);
                name[nlen] = '\0';
                memcpy(st, sp + 1, slen);
                st[slen] = '\0';
                printf("%s{\"name\":", first ? "" : ",");
                json_str(name);
                printf(",\"status\":");
                json_str(st);
                putchar('}');
                first = 0;
            }
        }
        p = eol ? eol + 1 : p + len;
    }
    puts("]}");
    return 0;
}

int main(int argc, char **argv)
{
    const char *opt_player = NULL, *cmd, *arg;
    char sel[MC_MAX_PLAYER_LEN + 1];
    const char *player;
    mc_status s;
    int i = 1;

    while (i < argc && argv[i][0] == '-' && argv[i][1] != '\0' &&
           !(argv[i][1] >= '0' && argv[i][1] <= '9'))
    {
        if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--player") == 0) &&
            i + 1 < argc)
        {
            opt_player = argv[i + 1];
            i += 2;
        }
        else if (strncmp(argv[i], "--player=", 9) == 0)
        {
            opt_player = argv[i] + 9;
            i++;
        }
        else
            return usage("unknown option");
    }
    if (i >= argc)
        return usage("missing command");
    cmd = argv[i++];
    arg = i < argc ? argv[i++] : NULL;
    if (i < argc)
        return usage("too many arguments");

    if (strcmp(cmd, "players") == 0)
        return cmd_players();

    /* Everything else acts on one concrete player. */
    if (opt_player != NULL)
        player = opt_player;
    else
    {
        s = mc_select_player(sel, sizeof sel);
        if (s != MC_OK)
            return fail(s);
        player = sel;
    }

    if (strcmp(cmd, "select") == 0)
    {
        begin("select", player);
        puts("}");
        return 0;
    }

    if (strcmp(cmd, "play") == 0 || strcmp(cmd, "pause") == 0 ||
        strcmp(cmd, "toggle") == 0 || strcmp(cmd, "stop") == 0 ||
        strcmp(cmd, "next") == 0 || strcmp(cmd, "prev") == 0)
    {
        if (arg != NULL)
            return usage("this command takes no arguments");
        if (strcmp(cmd, "play") == 0)
            s = mc_play(player);
        else if (strcmp(cmd, "pause") == 0)
            s = mc_pause(player);
        else if (strcmp(cmd, "toggle") == 0)
            s = mc_play_pause(player);
        else if (strcmp(cmd, "stop") == 0)
            s = mc_stop(player);
        else if (strcmp(cmd, "next") == 0)
            s = mc_next(player);
        else
            s = mc_previous(player);
        if (s != MC_OK)
            return fail(s);
        begin(cmd, player);
        puts("}");
        return 0;
    }

    if (strcmp(cmd, "status") == 0)
    {
        char st[32];

        if (arg != NULL)
            return usage("status takes no arguments");
        s = mc_get_status(player, st, sizeof st);
        if (s != MC_OK)
            return fail(s);
        begin("status", player);
        printf(",\"status\":");
        json_str(st);
        puts("}");
        return 0;
    }

    if (strcmp(cmd, "now") == 0)
    {
        char st[32];
        mc_metadata m;
        double pos;

        if (arg != NULL)
            return usage("now takes no arguments");
        s = mc_get_metadata(player, &m);
        if (s != MC_OK)
            return fail(s);
        if (mc_get_status(player, st, sizeof st) != MC_OK)
            st[0] = '\0';
        begin("now", player);
        printf(",\"status\":");
        json_str(st);
        printf(",\"artist\":");
        json_str(m.artist);
        printf(",\"title\":");
        json_str(m.title);
        printf(",\"album\":");
        json_str(m.album);
        if (mc_get_position(player, &pos) == MC_OK)
            printf(",\"position\":%.2f", pos);
        puts("}");
        return 0;
    }

    if (strcmp(cmd, "volume") == 0)
    {
        double cur, v;

        if (arg == NULL)
        {
            s = mc_get_volume(player, &cur);
            if (s != MC_OK)
                return fail(s);
            begin("volume", player);
            printf(",\"volume\":%.0f}\n", cur * 100.0);
            return 0;
        }
        if (!parse_num(arg, &v))
            return usage("volume needs a number");
        if (arg[0] == '+' || arg[0] == '-')
        {
            s = mc_get_volume(player, &cur);
            if (s != MC_OK)
                return fail(s);
            v = cur * 100.0 + v;
        }
        if (v < 0.0)
            v = 0.0;
        if (v > 100.0)
            v = 100.0;
        s = mc_set_volume(player, v / 100.0);
        if (s != MC_OK)
            return fail(s);
        begin("volume", player);
        printf(",\"volume\":%.0f}\n", v);
        return 0;
    }

    if (strcmp(cmd, "seek") == 0)
    {
        double v;

        if (arg == NULL || !parse_num(arg, &v))
            return usage("seek needs a number of seconds");
        s = mc_seek(player, v);
        if (s != MC_OK)
            return fail(s);
        begin("seek", player);
        puts("}");
        return 0;
    }

    if (strcmp(cmd, "position") == 0)
    {
        double v;

        if (arg == NULL)
        {
            s = mc_get_position(player, &v);
            if (s != MC_OK)
                return fail(s);
            begin("position", player);
            printf(",\"position\":%.2f}\n", v);
            return 0;
        }
        if (!parse_num(arg, &v))
            return usage("position needs a number of seconds");
        s = mc_set_position(player, v);
        if (s != MC_OK)
            return fail(s);
        begin("position", player);
        puts("}");
        return 0;
    }

    if (strcmp(cmd, "shuffle") == 0)
    {
        int on;

        if (arg != NULL && strcasecmp(arg, "on") == 0)
            on = 1;
        else if (arg != NULL && strcasecmp(arg, "off") == 0)
            on = 0;
        else
            return usage("shuffle needs on or off");
        s = mc_set_shuffle(player, on);
        if (s != MC_OK)
            return fail(s);
        begin("shuffle", player);
        puts("}");
        return 0;
    }

    if (strcmp(cmd, "loop") == 0)
    {
        mc_loop mode;

        if (arg != NULL && strcasecmp(arg, "none") == 0)
            mode = MC_LOOP_NONE;
        else if (arg != NULL && strcasecmp(arg, "track") == 0)
            mode = MC_LOOP_TRACK;
        else if (arg != NULL && strcasecmp(arg, "playlist") == 0)
            mode = MC_LOOP_PLAYLIST;
        else
            return usage("loop needs none, track or playlist");
        s = mc_set_loop(player, mode);
        if (s != MC_OK)
            return fail(s);
        begin("loop", player);
        puts("}");
        return 0;
    }

    return usage("unknown command");
}