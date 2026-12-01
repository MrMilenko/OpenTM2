/* Replays (vplus/replay.c, docs/REPLAYS.md): Options > Replays' side */
#pragma once
enum { REPLAY_INFO_BATTLES = 40 };
typedef struct {
    char file[256];      /* its file name in replays/ */
    char name[64];       /* as shown: the file's name without .tm2r */
    char date[24];       /* "2026-11-30 14:39" */
    char version[16];    /* the game's version that recorded it */
    char type[40];       /* its first battle's game type */
    char result[64];     /* its last battle's result line */
    int arena;           /* its first battle's arena (the game's level number) */
    char missing[64];    /* a mod it was recorded with that is not here (that version), else empty */
    unsigned char arenas[REPLAY_INFO_BATTLES]; /* each battle's arena (the game's level number), the first ones */
    char layout[40];     /* the game's memory layout it needs (replay_layout; older files: their version's, if known) */
    int battles, online, named, same_version;
    int same_layout;     /* this version can play it: the same version, or another at the same layout (may differ) */
    long bytes;
} ReplayInfo;
int replays_list(ReplayInfo *out, int max);         /* the files, newest first */
int replay_rename(const char *file, const char *name); /* 1 done (renamed: kept for good) */
int replay_delete(const char *file);
void replay_select(const char *file);              /* to watch: the title screen starts it (replay_launch) */
void replay_select_at(const char *file, int battle); /* from its battle (0 its first; RESTART: from there again) */
int replay_pending(void);
const char *replay_pending_path(void);
void replay_pending_clear(void);
int replays_record(void);
void replays_set_record(int on);
int replays_keep(void);
void replays_set_keep(int n);
void replay_stop(void);
int replay_playing(void);
int replay_more_battles(void); /* a battle still to come after this one */
