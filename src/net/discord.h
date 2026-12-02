/* Discord Rich Presence (net/discord.c): what this player is doing on their Discord profile, and Join from Discord.
 * Talks to the Discord app on this PC over its local connection (no Discord library); does nothing without it. */
#pragma once
#include <stdint.h>

/* the game's state for the profile: details (the first line, "Versus Tournament: stage 3 of 8"), state (the second,
 * "Online: 6 of 16 players"); party: a server's id (NULL: none), its players and room; join: what a friend's Join
 * gives back (NULL: no Join button); start: when this activity began (seconds since 1970, 0: none) */
void discord_set(const char *details, const char *state, const char *party, int size, int max, const char *join, int64_t start);
void discord_frame(void);                    /* each frame: the activity sent when it changes (a worker thread talks) */
int discord_take_join(char *out, int cap);   /* a friend's Join clicked in Discord: its join text (1), else 0 */
void discord_shutdown(void);
