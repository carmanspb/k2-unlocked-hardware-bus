// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#define _GNU_SOURCE
#include "journal.h"
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define JOURNAL_MAGIC UINT32_C(0x324b4c4a)
#define JOURNAL_VERSION UINT32_C(1)

struct journal_payload {
    uint32_t magic, version;
    uint8_t dirty, address, function, count;
    struct wire_key keys[QUARANTINE_SLOTS];
    uint32_t checksum;
};

struct journal_record {
    _Atomic uint32_t sequence;
    struct journal_payload payload;
};

static uint32_t checksum(const struct journal_payload *p)
{
    const uint8_t *bytes=(const uint8_t *)p;
    uint32_t h=UINT32_C(2166136261);
    for(size_t i=0;i<offsetof(struct journal_payload,checksum);i++)
        h=(h^bytes[i])*UINT32_C(16777619);
    return h;
}

static bool key_present(const struct wire_key *keys,unsigned n,struct wire_key key)
{
    for(unsigned i=0;i<n;i++)
        if(keys[i].address==key.address && keys[i].function==key.function) return true;
    return false;
}

static bool payload_valid(const struct journal_payload *p)
{
    if(p->magic!=JOURNAL_MAGIC || p->version!=JOURNAL_VERSION ||
       p->dirty>JOURNAL_GLOBAL || p->count>QUARANTINE_SLOTS ||
       checksum(p)!=p->checksum) return false;
    if(p->dirty==JOURNAL_CLEAN && (p->address||p->function)) return false;
    if(p->dirty!=JOURNAL_CLEAN && !p->address) return false;
    for(unsigned i=0;i<p->count;i++)
        if(!p->keys[i].address || key_present(p->keys,i,p->keys[i])) return false;
    return true;
}

bool journal_store(struct journal *j,enum journal_dirty kind,uint8_t address,
                   uint8_t function,const struct wire_key *keys,unsigned count)
{
    if(!j->record) return true; // diagnostic-only read-only mode
    if(count>QUARANTINE_SLOTS || kind>JOURNAL_GLOBAL) return false;
    struct journal_payload p={.magic=JOURNAL_MAGIC,.version=JOURNAL_VERSION,
        .dirty=(uint8_t)kind,.address=address,.function=function,.count=(uint8_t)count};
    if(count) memcpy(p.keys,keys,count*sizeof(*keys));
    p.checksum=checksum(&p);
    if(!payload_valid(&p)) return false;
    uint32_t seq=atomic_load_explicit(&j->record->sequence,memory_order_acquire);
    if((seq&1) || seq>UINT32_MAX-2) return false;
    // One reactor writer. The odd generation marks any interrupted record
    // write as unknown; no per-transaction syscall or disk sync is needed
    // for a process crash on the protected runtime tmpfs.
    atomic_store_explicit(&j->record->sequence,seq+1,memory_order_seq_cst);
    j->record->payload=p;
    atomic_store_explicit(&j->record->sequence,seq+2,memory_order_seq_cst);
    return true;
}

static bool restore(struct journal *j,struct wire_key *keys,unsigned *count)
{
    uint32_t seq=atomic_load_explicit(&j->record->sequence,memory_order_acquire);
    struct journal_payload p=j->record->payload;
    if((seq&1) || !payload_valid(&p) || p.dirty==JOURNAL_GLOBAL)
        return false;
    *count=p.count;
    memcpy(keys,p.keys,p.count*sizeof(*keys));
    if(p.dirty!=JOURNAL_CLEAN) {
        struct wire_key key={.address=p.address,
            .function=p.dirty==JOURNAL_MUTATION?JOURNAL_WILDCARD_FUNCTION:p.function};
        if(!key_present(keys,*count,key)) {
            if(*count==QUARANTINE_SLOTS) return false;
            keys[(*count)++]=key;
        }
    }
    return journal_store(j,JOURNAL_CLEAN,0,0,keys,*count);
}

bool journal_open(struct journal *j,const char *socket_path,
                  struct wire_key keys[QUARANTINE_SLOTS],unsigned *count)
{
    *j=(struct journal){.fd=-1};
    char path[PATH_MAX];
    int n=snprintf(path,sizeof(path),"%s.lease",socket_path);
    if(n<0 || n>=(int)sizeof(path)) return false;
    j->fd=open(path,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    if(j->fd<0 || flock(j->fd,LOCK_EX|LOCK_NB)<0) return false;
    struct stat st;
    if(fstat(j->fd,&st)<0 || !S_ISREG(st.st_mode) ||
       st.st_uid!=geteuid() || (st.st_mode&0077) || st.st_nlink!=1) return false;
    bool fresh=st.st_size==0;
    if(fresh) {
        struct stat endpoint;
        // An orphan endpoint from a prior owner without a readable journal
        // is not a clean handoff in protocol mode.
        if(lstat(socket_path,&endpoint)==0) return false;
        if(ftruncate(j->fd,(off_t)sizeof(*j->record))) return false;
    } else if(st.st_size!=(off_t)sizeof(*j->record)) return false;
    void *mapped=mmap(NULL,sizeof(*j->record),PROT_READ|PROT_WRITE,MAP_SHARED,j->fd,0);
    if(mapped==MAP_FAILED) return false;
    j->record=mapped;
    if(!atomic_is_lock_free(&j->record->sequence)) return false;
    if(fresh) {
        atomic_init(&j->record->sequence,0);
        *count=0;
        return journal_store(j,JOURNAL_CLEAN,0,0,keys,0);
    }
    return restore(j,keys,count);
}

void journal_close(struct journal *j)
{
    if(j->record) munmap(j->record,sizeof(*j->record));
    if(j->fd>=0) close(j->fd);
    *j=(struct journal){.fd=-1};
}
