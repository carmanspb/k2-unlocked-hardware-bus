// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef K2_JOURNAL_H
#define K2_JOURNAL_H
#include <stdbool.h>
#include <stdint.h>

enum { QUARANTINE_SLOTS=32, JOURNAL_WILDCARD_FUNCTION=0xff };
enum journal_dirty { JOURNAL_CLEAN, JOURNAL_READ, JOURNAL_MUTATION, JOURNAL_GLOBAL };
struct wire_key { uint8_t address, function; };
struct journal_record;
struct journal {
    int fd;
    struct journal_record *record;
};
bool journal_open(struct journal *, const char *socket_path,
                  struct wire_key keys[QUARANTINE_SLOTS], unsigned *count);
bool journal_store(struct journal *, enum journal_dirty,
                   uint8_t address, uint8_t function,
                   const struct wire_key *, unsigned count);
void journal_close(struct journal *);
#endif
