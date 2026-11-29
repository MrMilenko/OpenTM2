/* The ranked stats (v1.1.0; src/net/master.h REPORT, docs/STATS_FORMAT.md format 2): every machine's report of a
 * Ranked match, counted once most of the match's machines agree; the totals, ratings and the website's two files. */
#pragma once
#include <stdint.h>

void ranked_load(const char *db_path);                       /* its database (beside the accounts': tm2_ranked.db) */
void ranked_report(const uint8_t *d, int n, uint32_t now);   /* a REPORT packet, after its channel and kind */
void ranked_record(const uint8_t *d, int n, uint32_t now);   /* a RECORD packet (Co-op and Survival), the same */
void ranked_tick(uint32_t now);                              /* the website's files and the database, now and then */
void ranked_flush(uint32_t now);                             /* written now */
