// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

/* HOST TEST ONLY. Inject isolated synthetic /dev/pts UART faults.
 * Never package or load this shim on a printer. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>

#ifndef TIOCSERGETLSR
#define TIOCSERGETLSR 0x5459
#endif
#ifndef TIOCSER_TEMT
#define TIOCSER_TEMT 1
#endif
static ssize_t (*real_write)(int,const void*,size_t);
static ssize_t (*real_read)(int,void*,size_t);
static ssize_t (*real_send)(int,const void*,size_t,int);
static unsigned sends;
static unsigned target_reads;
static int (*real_ioctl)(int,unsigned long,...);
static const char *target, *mode;
static unsigned target_writes;
static uint64_t first_write_ns;
static atomic_bool log_blocked;
static int log_marker=-1, log_gate=-1;
static uint64_t mono_ns(void)
{
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)) return 0;
    return (uint64_t)t.tv_sec*UINT64_C(1000000000)+(uint64_t)t.tv_nsec;
}
__attribute__((constructor)) static void load(void)
{
    // POSIX dlsym returns the call target as void *. Avoid type-punning
    // lvalues when copying the representation into function pointers.
    _Static_assert(sizeof(real_write)==sizeof(void *),"unsupported ABI");
    _Static_assert(sizeof(real_ioctl)==sizeof(void *),"unsupported ABI");
    void *write_symbol=dlsym(RTLD_NEXT,"write");
    void *read_symbol=dlsym(RTLD_NEXT,"read");
    void *send_symbol=dlsym(RTLD_NEXT,"send");
    void *ioctl_symbol=dlsym(RTLD_NEXT,"ioctl");
    memcpy(&real_write,&write_symbol,sizeof(real_write));
    memcpy(&real_read,&read_symbol,sizeof(real_read));
    memcpy(&real_send,&send_symbol,sizeof(real_send));
    memcpy(&real_ioctl,&ioctl_symbol,sizeof(real_ioctl));
    target=getenv("K2_TEST_FAULT_TTY");
    mode=getenv("K2_TEST_FAULT_MODE");
    if(!target || strncmp(target,"/dev/pts/",9)!=0) target=NULL;
    const char *marker=getenv("K2_TEST_LOG_MARKER_FD"),*gate=getenv("K2_TEST_LOG_GATE_FD");
    if(marker&&gate){log_marker=atoi(marker);log_gate=atoi(gate);}
    atomic_init(&log_blocked,false);
}
static bool is_target(int fd)
{
    char path[64],link[256];
    if(!target || !mode) return false;
    int n=snprintf(path,sizeof(path),"/proc/self/fd/%d",fd);
    if(n<0 || (size_t)n>=sizeof(path)) return false;
    ssize_t len=readlink(path,link,sizeof(link)-1);
    if(len<0) return false;
    link[len]='\0';
    return strcmp(link,target)==0;
}
ssize_t write(int fd,const void *buf,size_t n)
{
    if(!real_write){errno=ENOSYS; return -1;}
    if(mode && !strcmp(mode,"slow_log") && log_marker>=0 && log_gate>=0) {
        struct stat a,b;
        if(fstat(fd,&a)==0 && fstat(STDERR_FILENO,&b)==0 && S_ISREG(a.st_mode) &&
           a.st_dev==b.st_dev && a.st_ino==b.st_ino && !atomic_exchange(&log_blocked,true)) {
            // Explicit handshake, no timing assumption: test holds a real
            // regular-file write until its UART reply has already completed.
            char release;
            (void)real_write(log_marker,"1",1);
            (void)real_read(log_gate,&release,1);
        }
    }
    if(!is_target(fd)) return real_write(fd,buf,n);
    if(!target_writes) first_write_ns=mono_ns();
    ++target_writes;
    bool partial=strcmp(mode,"partial")==0 || strcmp(mode,"partial_error")==0 || strcmp(mode,"partial_generation")==0;
    if(partial && target_writes==1 && n>1)
        return real_write(fd,buf,n/2);
    if(strcmp(mode,"partial_generation")==0 && target_writes>1 &&
       mono_ns()-first_write_ns<UINT64_C(200000000)) {errno=EAGAIN;return -1;}
    if(strcmp(mode,"partial_error")==0 && target_writes==2){
        errno=EIO; return -1;
    }
    return real_write(fd,buf,n);
}
ssize_t read(int fd,void *buf,size_t n)
{
    if(!real_read) {errno=ENOSYS;return -1;}
    if(is_target(fd) && target_writes) {
        ++target_reads;
        if(!strcmp(mode,"rx_eio")) {errno=EIO;return -1;}
        if(!strcmp(mode,"rx_eof")) return 0;
        if(target_reads==1 && !strcmp(mode,"rx_eagain")) {errno=EAGAIN;return -1;}
        if(target_reads==1 && !strcmp(mode,"rx_eintr")) {errno=EINTR;return -1;}
    }
    return real_read(fd,buf,n);
}
ssize_t send(int fd,const void *buf,size_t n,int flags)
{
    if(!real_send) {errno=ENOSYS;return -1;}
    if(target && mode && sends++==0) {
        if(!strcmp(mode,"send_eagain")) {errno=EAGAIN;return -1;}
        if(!strcmp(mode,"send_eintr")) {errno=EINTR;return -1;}
    }
    return real_send(fd,buf,n,flags);
}
int ioctl(int fd,unsigned long req,...)
{
    if(!real_ioctl){errno=ENOSYS;return -1;}
    if(req==TIOCEXCL || req==TIOCNXCL) return real_ioctl(fd,req);
    va_list ap;
    va_start(ap,req);
    void *arg=va_arg(ap,void*);
    va_end(ap);
    if(req==TIOCSERGETLSR && is_target(fd)) {
        if(!arg){errno=EINVAL;return -1;}
        if(!strcmp(mode,"unsupported_after_tx") && target_writes) {
            errno=ENOTTY; return -1;
        }
        int flags=TIOCSER_TEMT;
        if(strcmp(mode,"stuck_temt")==0 || strcmp(mode,"stop_drain")==0) flags=0;
        if(strcmp(mode,"delayed_temt")==0 &&
           (mono_ns()-first_write_ns)<UINT64_C(20000000)) flags=0;
        *(int*)arg=flags;
        return 0;
    }
    return real_ioctl(fd,req,arg);
}
