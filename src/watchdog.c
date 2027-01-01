// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "watchdog.h"
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <unistd.h>

// Prototype liveness budget, derived from existing 1s motor command
// budget, not a measured physical fail-stop guarantee. This watchdog
// generates no UART transactions and never paces application work.
enum { HEARTBEAT_PERIOD_MS=500, HEARTBEAT_DEADLINE_MS=1000 };

static bool signal_fd(int fd)
{
    uint64_t one=1;
    return write(fd,&one,sizeof(one))==(ssize_t)sizeof(one);
}

static bool consume(int fd)
{
    uint64_t value;
    return read(fd,&value,sizeof(value))==(ssize_t)sizeof(value);
}

static void *monitor(void *opaque)
{
    struct watchdog *w=opaque;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask,SIGTERM);
    sigaddset(&mask,SIGINT);
    if(pthread_sigmask(SIG_BLOCK,&mask,NULL)) _exit(70);
    for(;;) {
        struct pollfd stop={.fd=w->stop,.events=POLLIN};
        int r=poll(&stop,1,HEARTBEAT_PERIOD_MS);
        if(r>0) return NULL;
        if(r<0 && errno==EINTR) continue;
        if(r<0 || !signal_fd(w->ping)) _exit(70);
        struct pollfd wait[]={
            {.fd=w->stop,.events=POLLIN},
            {.fd=w->ack,.events=POLLIN},
        };
        // A blocked reactor cannot consume its eventfd or answer this
        // independent thread. Close all IPC and UART descriptors promptly.
        r=poll(wait,2,HEARTBEAT_DEADLINE_MS);
        if(r>0 && wait[0].revents) return NULL;
        if(r<=0 || !(wait[1].revents&POLLIN) || !consume(w->ack)) _exit(70);
    }
}

bool watchdog_init(struct watchdog *w)
{
    *w=(struct watchdog){.ping=-1,.ack=-1,.stop=-1};
    if((w->ping=eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC))<0 ||
       (w->ack=eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC))<0 ||
       (w->stop=eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC))<0)
        return false;
    pthread_attr_t attr;
    if(pthread_attr_init(&attr)) return false;
    int rc=pthread_attr_setstacksize(&attr,128u*1024u);
    if(!rc) rc=pthread_create(&w->worker,&attr,monitor,w);
    (void)pthread_attr_destroy(&attr);
    if(rc) return false;
    w->started=true;
    return true;
}

void watchdog_ack(struct watchdog *w)
{
    if(!consume(w->ping) || !signal_fd(w->ack)) _exit(70);
}

void watchdog_close(struct watchdog *w)
{
    if(w->started) {
        if(!signal_fd(w->stop)) _exit(70);
        (void)pthread_join(w->worker,NULL);
    }
    if(w->ping>=0) close(w->ping);
    if(w->ack>=0) close(w->ack);
    if(w->stop>=0) close(w->stop);
    w->started=false;
}
