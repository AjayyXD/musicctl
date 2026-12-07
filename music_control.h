#ifndef MUSIC_CONTROL_H
#define MUSIC_CONTROL_H

#include <stddef.h>

#define MC_MAX_PLAYER_LEN 64 /* longest accepted player name */
#define MC_FIELD_LEN 256     /* size of each metadata text field */

typedef enum
{
    MC_OK = 0,
    MC_ERR_INVALID_ARG,
    MC_ERR_NO_PLAYER,
    MC_ERR_TIMEOUT,
    MC_ERR_BACKEND,
    MC_ERR_SYSTEM
} mc_status;

typedef enum
{
    MC_LOOP_NONE = 0,
    MC_LOOP_TRACK,
    MC_LOOP_PLAYLIST
} mc_loop;

typedef struct
{
    char artist[MC_FIELD_LEN];
    char title[MC_FIELD_LEN];
    char album[MC_FIELD_LEN];
} mc_metadata;

/*
 * Every function taking `player` accepts NULL = auto-select:
 *   first Playing player, else first Paused player, else MC_ERR_NO_PLAYER.
 * An explicit name always bypasses the policy.
 */

/* Player selection / discovery */
mc_status mc_select_player(char *out, size_t out_len); /* out_len >= MC_MAX_PLAYER_LEN+1 */
mc_status mc_list_players(char *out, size_t out_len);  /* one name per line */
mc_status mc_list_states(char *out, size_t out_len);   /* "<name> <Status>" per line */

/* Transport */
mc_status mc_play(const char *player);
mc_status mc_pause(const char *player);
mc_status mc_play_pause(const char *player);
mc_status mc_stop(const char *player);
mc_status mc_next(const char *player);
mc_status mc_previous(const char *player);

/* Queries */
mc_status mc_get_status(const char *player, char *out, size_t out_len);
mc_status mc_now_playing(const char *player, char *out, size_t out_len);
mc_status mc_get_metadata(const char *player, mc_metadata *m);

/* Volume: player's own volume, 0.0 .. 1.0 */
mc_status mc_set_volume(const char *player, double level);
mc_status mc_get_volume(const char *player, double *level);

/* Position, in seconds */
mc_status mc_get_position(const char *player, double *seconds);
mc_status mc_set_position(const char *player, double seconds); /* absolute */
mc_status mc_seek(const char *player, double offset_seconds);  /* relative, may be negative */

/* Modes */
mc_status mc_set_shuffle(const char *player, int on);
mc_status mc_set_loop(const char *player, mc_loop mode);

const char *mc_status_name(mc_status s);

#endif