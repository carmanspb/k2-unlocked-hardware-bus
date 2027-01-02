// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#define _GNU_SOURCE
#include "logger.h"
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <stdint.h>

/* Match Klippy daily rotation and five dated backups. Summary-only logging
 * also has a hard 1 MiB per-day safeguard: no extra files or wire waits. */
#define LOG_NAME "k2-hardware-bus.log"
#define LOG_LIMIT (1024u*1024u)
#define STREAM_LIMIT (128u*1024u*1024u)
#define LOG_BACKUPS 5u
#define LOG_LINE_MAX 640u
#define COMPACT_NAME ".k2-hardware-bus.log.compact"
static bool date_at(time_t at,char d[11])
{
    struct tm t;
    return localtime_r(&at,&t)!=NULL && strftime(d,11,"%Y-%m-%d",&t)==10;
}
static bool log_name(const char *name)
{
    size_t base=strlen(LOG_NAME);
    if(strlen(name)!=base+11 || memcmp(name,LOG_NAME,base) || name[base]!='.')return false;
    for(unsigned i=0;i<10;i++) {
        char c=name[base+1+i];
        if(i==4 || i==7) {if(c!='-')return false;}
        else if(c<'0'||c>'9')return false;
    }
    return true;
}
static bool regular_log(int fd,struct stat *st)
{
    return fstat(fd,st)==0 && S_ISREG(st->st_mode) && st->st_nlink==1 &&
           (st->st_uid==0 || st->st_uid==geteuid()) && !(st->st_mode&0002) && st->st_size>=0;
}
/* The service's private umask must not suppress group READ of its
 * support summary. Change only a verified singly-linked, account-owned
 * file in the service's own group. No directory or process umask change. */
static bool support_log_mode(int fd,const struct stat *st)
{
    if(st->st_gid!=getegid())return false;
    if((st->st_mode&07777)==0640)return true;
    return st->st_uid==geteuid() && fchmod(fd,0640)==0;
}

static bool backup_log_mode(int dir,const char *name,const struct stat *expected)
{
    if(expected->st_gid!=getegid())return false;
    if((expected->st_mode&07777)==0640)return true;
    int fd=openat(dir,name,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)return false;
    struct stat st;
    bool ok=regular_log(fd,&st) && st.st_dev==expected->st_dev &&
        st.st_ino==expected->st_ino && support_log_mode(fd,&st);
    close(fd);
    return ok;
}
/* Retain only five newest dated regular files; ignore unrelated names and
 * refuse to touch symlinks/nonregular data. Fixed storage, no allocation list. */
static bool prune(struct bus_logger *l)
{
    int dir=l->dir;
    for(;;) {
        int copy=openat(dir,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
        if(copy<0)return false;
        DIR *stream=fdopendir(copy);
        if(!stream){close(copy);return false;}
        char oldest[sizeof(LOG_NAME)+11]={0};unsigned count=0;
        uint64_t oldest_size=0;
        struct dirent *entry;
        errno=0;
        while((entry=readdir(stream))) {
            if(!log_name(entry->d_name))continue;
            struct stat st;
            if(fstatat(dir,entry->d_name,&st,AT_SYMLINK_NOFOLLOW)<0 ||
               !S_ISREG(st.st_mode) || st.st_nlink!=1 ||
               (st.st_uid!=0 && st.st_uid!=geteuid()) || (st.st_mode&0002) ||
               !backup_log_mode(dir,entry->d_name,&st)) { closedir(stream);return false; }
            ++count;
            if(!oldest[0] || strcmp(entry->d_name,oldest)<0) {
                memcpy(oldest,entry->d_name,strlen(entry->d_name)+1);
                oldest_size=(uint64_t)st.st_size;
            }
        }
        bool ok=!errno;
        closedir(stream);
        if(!ok)return false;
        if(count<=LOG_BACKUPS)return true;
        if(unlinkat(dir,oldest,0)<0)return false;
        ++l->retired_files;l->retired_bytes+=oldest_size;
    }
}
/* Recover a record boundary after an interrupted append. Scan at most
 * one capped log, never silently concatenate a new record onto old partial
 * bytes. Oversized unknown tails degrade logging rather than destructive trim. */
static bool repair_tail(struct bus_logger *l)
{
    if(!l->size)return true;
    size_t position=l->size,remaining=LOG_LIMIT;
    char buf[4096];
    while(position && remaining) {
        size_t n=position<sizeof(buf)?position:sizeof(buf);
        if(n>remaining)n=remaining;
        ssize_t got=pread(l->file,buf,n,(off_t)(position-n));
        if(got<0 && errno==EINTR)continue;
        if(got!=(ssize_t)n)return false;
        char *last=memrchr(buf,'\n',n);
        if(last) {
            size_t end=position-n+(size_t)(last-buf)+1;
            if(end==l->size)return true;
            if(ftruncate(l->file,(off_t)end)<0)return false;
            l->repaired_bytes+=l->size-end;l->size=end;return true;
        }
        position-=n;remaining-=n;
    }
    if(position || ftruncate(l->file,0)<0)return false;
    l->repaired_bytes+=l->size;l->size=0;return true;
}
static bool open_log(struct bus_logger *l)
{
    l->file=openat(l->dir,LOG_NAME,O_RDWR|O_CREAT|O_APPEND|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0640);
    struct stat st;
    if(l->file<0)return false;
    if(!regular_log(l->file,&st) || !support_log_mode(l->file,&st)) {
        close(l->file);l->file=-1;return false;
    }
    l->size=(size_t)st.st_size;
    return date_at(st.st_mtime,l->day) && repair_tail(l);
}
static bool rotate(struct bus_logger *l,const char today[11])
{
    if(!strcmp(today,l->day))return true;
    /* Clock rollback must not clobber later dated backups. No extra rollover
     * when the real-time clock runs backwards; continue same capped file. */
    if(strcmp(today,l->day)<0)return true;
    if(l->file<0)return false;
    struct stat current,path;
    if(!regular_log(l->file,&current) || fstatat(l->dir,LOG_NAME,&path,AT_SYMLINK_NOFOLLOW)<0 ||
       current.st_dev!=path.st_dev || current.st_ino!=path.st_ino)return false;
    char name[sizeof(LOG_NAME)+11];
    int n=snprintf(name,sizeof(name),"%s.%s",LOG_NAME,l->day);
    if(n<0 || (size_t)n>=sizeof(name))return false;
    if(renameat2(l->dir,LOG_NAME,l->dir,name,RENAME_NOREPLACE)<0) {
        // Clock rollback/restart can revisit a date with an existing valid
        // backup. Preserve both files; defer another rollover until the
        // following date rather than overwrite evidence or deny service.
        struct stat old;
        if(errno!=EEXIST || fstatat(l->dir,name,&old,AT_SYMLINK_NOFOLLOW)<0 ||
           !S_ISREG(old.st_mode) || old.st_nlink!=1 ||
           (old.st_uid!=0 && old.st_uid!=geteuid()))return false;
        atomic_fetch_add_explicit(&l->rotation_conflicts,1,memory_order_relaxed);
        memcpy(l->day,today,11);
        return true;
    }
    close(l->file);l->file=-1;
    if(!open_log(l))return false;
    memcpy(l->day,today,11);
    return prune(l);
}
static int open_directory(const char *path)
{
    /* Only exact log basename, absolute path, no symlink traversal or .. */
    char copy[1024];size_t n=strlen(path);
    if(!n || n>=sizeof(copy) || path[0]!='/')return -1;
    memcpy(copy,path,n+1);
    char *base=strrchr(copy,'/');
    if(!base || strcmp(base+1,LOG_NAME))return -1;
    *base=0;
    int root_access=base==copy?O_RDONLY:O_PATH;
    int fd=open("/",root_access|O_DIRECTORY|O_CLOEXEC);
    char *part=copy+1;
    while(fd>=0 && *part) {
        char *slash=strchr(part,'/');if(slash)*slash=0;
        if(!strcmp(part,".") || !strcmp(part,"..") || !*part){close(fd);return -1;}
        // Search permission is enough on ancestors; only the final log
        // directory needs a readable FD for flock, iteration and rotation.
        int access=slash?O_PATH:O_RDONLY;
        int next=openat(fd,part,access|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        close(fd);fd=next;
        if(!slash)break;
        part=slash+1;
    }
    return fd;
}
static uint64_t lines(const char *data,size_t n)
{
    uint64_t count=0;
    for(size_t i=0;i<n;i++)if(data[i]=='\n')++count;
    return count;
}
static bool write_all(int fd,const char *data,size_t n)
{
    while(n) {
        ssize_t wrote=write(fd,data,n);
        if(wrote<0 && errno==EINTR)continue;
        if(wrote<=0)return false;
        data+=wrote;n-=(size_t)wrote;
    }
    return true;
}
static bool current_log(const struct bus_logger *l)
{
    struct stat file,path;
    return regular_log(l->file,&file) && fstatat(l->dir,LOG_NAME,&path,AT_SYMLINK_NOFOLLOW)==0 &&
           file.st_dev==path.st_dev && file.st_ino==path.st_ino;
}
/* If a same-day restart consumed the previous terminal reserve, preserve
 * the newest complete old records and latest terminal in one capped current
 * file. This runs only in the writer after transport closure. No raw data or
 * dated backup is overwritten, and a failed compaction leaves the old file. */
static size_t final_loss_record(const struct bus_logger *l,char out[LOG_LINE_MAX],uint64_t compacted)
{
    int n=snprintf(out,LOG_LINE_MAX,
       "k2-bus event=log_sink_final dropped=%llu format_dropped=%llu rotation_conflicts=%llu retired_files=%llu retired_bytes=%llu repaired_bytes=%llu compacted_bytes=%llu sink_problem=%u\n",
       (unsigned long long)atomic_load_explicit(&l->dropped,memory_order_relaxed),
       (unsigned long long)atomic_load_explicit(&l->format_dropped,memory_order_relaxed),
       (unsigned long long)atomic_load_explicit(&l->rotation_conflicts,memory_order_relaxed),
       (unsigned long long)l->retired_files,(unsigned long long)l->retired_bytes,
       (unsigned long long)l->repaired_bytes,(unsigned long long)compacted,
       (unsigned)atomic_load_explicit(&l->sink_problem,memory_order_relaxed));
    return n>0 && (size_t)n<LOG_LINE_MAX?(size_t)n:0;
}

static bool compact_terminal(struct bus_logger *l,const char *data,size_t n)
{
    if(n>LOG_LINE_MAX || !current_log(l) || !repair_tail(l))return false;
    int out=openat(l->dir,COMPACT_NAME,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(out<0)return false;
    char buf[4096];size_t kept=0;
    size_t keep_limit=LOG_LIMIT-n-LOG_LINE_MAX;
    size_t offset=l->size>keep_limit?l->size-keep_limit:0;
    bool aligned=offset==0,ok=true;
    while(offset<l->size && ok) {
        size_t want=l->size-offset;
        if(want>sizeof(buf))want=sizeof(buf);
        ssize_t got=pread(l->file,buf,want,(off_t)offset);
        if(got<0 && errno==EINTR)continue;
        if(got<=0){ok=false;break;}
        offset+=(size_t)got;
        size_t start=0;
        if(!aligned) {
            char *lf=memchr(buf,'\n',(size_t)got);
            if(!lf)continue;
            start=(size_t)(lf-buf)+1;aligned=true;
        }
        size_t size=(size_t)got-start;
        if(size>keep_limit-kept || !write_all(out,buf+start,size)){ok=false;break;}
        kept+=size;
    }
    char receipt[LOG_LINE_MAX];uint64_t evicted=l->size-kept;
    size_t receipt_n=final_loss_record(l,receipt,l->compacted_bytes+evicted);
    ok=ok && receipt_n && write_all(out,receipt,receipt_n) &&
       write_all(out,data,n) && current_log(l);
    struct stat st;
    if(ok)ok=regular_log(out,&st) && support_log_mode(out,&st);
    if(close(out)<0)ok=false;
    if(ok)ok=renameat(l->dir,COMPACT_NAME,l->dir,LOG_NAME)==0;
    if(ok)l->compacted_bytes+=evicted;
    if(!ok)(void)unlinkat(l->dir,COMPACT_NAME,0);
    return ok;
}
static void sink_warning(struct bus_logger *l)
{
    // Health exposes the failure even if every external sink is unavailable.
    atomic_store_explicit(&l->sink_problem,true,memory_order_relaxed);
}
static void append_batch(struct bus_logger *l,const char *data,size_t n,bool terminal)
{
    char today[11];
    size_t cap=l->stream_only?STREAM_LIMIT:LOG_LIMIT;
    size_t limit=terminal?cap:cap-LOG_LINE_MAX;
    if(!l->stream_only && (!date_at(time(NULL),today) || !rotate(l,today) ||
       (terminal && !repair_tail(l)))) {
        sink_warning(l);
        atomic_fetch_add_explicit(&l->dropped,lines(data,n),memory_order_relaxed);return;
    }
    char terminal_group[2*LOG_LINE_MAX];
    if(terminal) {
        size_t receipt_n=final_loss_record(l,terminal_group,l->compacted_bytes);
        if(!receipt_n || n>LOG_LINE_MAX) {
            sink_warning(l);atomic_fetch_add_explicit(&l->dropped,lines(data,n),memory_order_relaxed);return;
        }
        if(!l->stream_only && (l->size>=limit || n+receipt_n>limit-l->size)) {
            if(!compact_terminal(l,data,n)) {
                sink_warning(l);
                atomic_fetch_add_explicit(&l->dropped,lines(data,n),memory_order_relaxed);
            }
            return;
        }
        if(l->size<limit && n+receipt_n<=limit-l->size) {
            memcpy(terminal_group+receipt_n,data,n);
            data=terminal_group;n+=receipt_n;
        }
        // Preserve original terminal if a capped diagnostic stream has
        // space only for it. No guarantee a broken sink can report itself.
    }
    if(l->size>=limit) {
        atomic_fetch_add_explicit(&l->dropped,lines(data,n),memory_order_relaxed);return;
    }
    size_t chosen=n;
    if(chosen>limit-l->size) {
        chosen=limit-l->size;
        while(chosen && data[chosen-1]!='\n')--chosen;
        atomic_fetch_add_explicit(&l->dropped,lines(data+chosen,n-chosen),memory_order_relaxed);
    }
    size_t done=0;
    while(done<chosen) {
        ssize_t w=write(l->file,data+done,chosen-done);
        if(w<0 && errno==EINTR)continue;
        if(w<=0){sink_warning(l);atomic_fetch_add_explicit(&l->dropped,lines(data+done,chosen-done),memory_order_relaxed);
            if(!l->stream_only && !repair_tail(l))l->size=LOG_LIMIT;
            break;}
        done+=(size_t)w;l->size+=(size_t)w;
    }
}
static void *writer(void *arg)
{
    struct bus_logger *l=arg;
    /* Block only here, take what the pipe already has, never sleep to form a
     * batch. Each producer record is atomic; a read can still split one. */
    char batch[4096+LOG_LINE_MAX];size_t carry=0;
    for(;;) {
        ssize_t n=read(l->reader,batch+carry,sizeof(batch)-carry);
        if(n<0 && errno==EINTR)continue;
        if(n<=0)break;
        size_t total=carry+(size_t)n;
        char *last=memrchr(batch,'\n',total);
        size_t complete=last?(size_t)(last-batch)+1:0;
        if(complete)append_batch(l,batch,complete,false);
        carry=total-complete;
        if(carry>=LOG_LINE_MAX) { atomic_fetch_add_explicit(&l->dropped,1,memory_order_relaxed);carry=0; }
        else if(carry)memmove(batch,batch+complete,carry);
    }
    if(carry)atomic_fetch_add_explicit(&l->dropped,1,memory_order_relaxed);
    if(atomic_load_explicit(&l->terminal_ready,memory_order_acquire))
        append_batch(l,l->terminal,l->terminal_size,true);
    close(l->reader);l->reader=-1;
    return NULL;
}
static void reset_logger(struct bus_logger *l)
{
    *l=(struct bus_logger){.dir=-1,.file=-1,.reader=-1,.writer=-1};
    atomic_init(&l->dropped,0);atomic_init(&l->rotation_conflicts,0);atomic_init(&l->format_dropped,0);
    atomic_init(&l->sink_problem,false);atomic_init(&l->terminal_ready,false);
}
static bool start_writer(struct bus_logger *l)
{
    int fds[2];
    if(pipe2(fds,O_CLOEXEC)<0)return false;
    l->reader=fds[0];l->writer=fds[1];
    int flags=fcntl(l->writer,F_GETFL);
    if(flags<0 || fcntl(l->writer,F_SETFL,flags|O_NONBLOCK)<0)return false;
    pthread_attr_t attr;
    if(pthread_attr_init(&attr))return false;
    bool ok=!pthread_attr_setstacksize(&attr,64u*1024u) && !pthread_create(&l->thread,&attr,writer,l);
    pthread_attr_destroy(&attr);
    l->running=ok;return ok;
}
bool bus_logger_start(struct bus_logger *l,const char *path)
{
    reset_logger(l);
    l->dir=open_directory(path);
    char today[11];
    // Hold across all rotations; another service attempt cannot touch the
    // same log before failing exclusive UART ownership. No extra lock file.
    if(l->dir<0 || flock(l->dir,LOCK_EX|LOCK_NB)<0 || !open_log(l) ||
       !date_at(time(NULL),today) || !rotate(l,today) || !prune(l))goto fail;
    struct stat stale;
    if(fstatat(l->dir,COMPACT_NAME,&stale,AT_SYMLINK_NOFOLLOW)==0 &&
       S_ISREG(stale.st_mode) && stale.st_nlink==1 && stale.st_uid==geteuid())
        (void)unlinkat(l->dir,COMPACT_NAME,0);
    if(start_writer(l))return true;
fail:
    bus_logger_close(l);return false;
}
bool bus_logger_stream_start(struct bus_logger *l,int fd)
{
    reset_logger(l);
    struct stat st;
    if(fstat(fd,&st)<0 || !(S_ISREG(st.st_mode)||S_ISFIFO(st.st_mode)||S_ISSOCK(st.st_mode)||
       (S_ISCHR(st.st_mode)&&major(st.st_rdev)==1&&minor(st.st_rdev)==3)))return false;
    l->file=fcntl(fd,F_DUPFD_CLOEXEC,3);l->stream_only=true;
    if(l->file>=0 && start_writer(l))return true;
    bus_logger_close(l);return false;
}
void bus_logger_reject_format(struct bus_logger *l)
{
    if(!l)return;
    atomic_fetch_add_explicit(&l->format_dropped,1,memory_order_relaxed);
    atomic_fetch_add_explicit(&l->dropped,1,memory_order_relaxed);
}
void bus_logger_write(struct bus_logger *l,const char *data,size_t n)
{
    if(!l || !l->running)return;
    if(!n || n>LOG_LINE_MAX){bus_logger_reject_format(l);return;}
    if(write(l->writer,data,n)!=(ssize_t)n) {
        if(errno==EPIPE || errno==EBADF) sink_warning(l);
        atomic_fetch_add_explicit(&l->dropped,1,memory_order_relaxed);
    }
}
/* Exactly one terminal summary, reserved capacity even when normal queue
 * or daily log budget is full. Writer consumes it only after pipe EOF. */
void bus_logger_terminal(struct bus_logger *l,const char *data,size_t n)
{
    if(!l || !l->running)return;
    if(!n || n>sizeof(l->terminal)){bus_logger_reject_format(l);return;}
    memcpy(l->terminal,data,n);l->terminal_size=n;
    atomic_store_explicit(&l->terminal_ready,true,memory_order_release);
}
static void close_input(struct bus_logger *l)
{
    if(l && l->writer>=0){close(l->writer);l->writer=-1;}
}
static void close_until(struct bus_logger *l,const struct timespec *end)
{
    if(!l)return;
    if(l->running) {
        // Only after UART transport closure. If storage is wedged, main
        // exits; the logger never owns permission to keep the bus alive.
        if(!end || pthread_timedjoin_np(l->thread,NULL,end)!=0)return;
        l->running=false;
    }
    if(l->reader>=0){close(l->reader);l->reader=-1;}
    if(l->file>=0){close(l->file);l->file=-1;}
    if(l->dir>=0){close(l->dir);l->dir=-1;}
}
void bus_logger_close_pair(struct bus_logger *a,struct bus_logger *b)
{
    close_input(a);close_input(b);
    struct timespec end;
    bool timed=clock_gettime(CLOCK_REALTIME,&end)==0;
    if(timed)end.tv_sec++;
    close_until(a,timed?&end:NULL);close_until(b,timed?&end:NULL);
}
void bus_logger_close(struct bus_logger *l)
{
    bus_logger_close_pair(l,NULL);
}
