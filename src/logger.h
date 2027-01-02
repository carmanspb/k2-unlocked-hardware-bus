// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_BUS_LOGGER_H
#define K2_BUS_LOGGER_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>

struct bus_logger {
    int dir, file, reader, writer;
    size_t size;
    char day[11];
    pthread_t thread;
    bool running, stream_only;
    atomic_uint_fast64_t dropped, rotation_conflicts, format_dropped;
    uint64_t retired_files, retired_bytes, repaired_bytes, compacted_bytes;
    atomic_bool sink_problem;
    char terminal[640];
    size_t terminal_size;
    atomic_bool terminal_ready;
};
bool bus_logger_start(struct bus_logger *,const char *path);
bool bus_logger_stream_start(struct bus_logger *,int fd);
void bus_logger_reject_format(struct bus_logger *);
void bus_logger_write(struct bus_logger *,const char *,size_t);
void bus_logger_terminal(struct bus_logger *,const char *,size_t);
void bus_logger_close(struct bus_logger *);
void bus_logger_close_pair(struct bus_logger *,struct bus_logger *);
#endif
