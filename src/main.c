// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "daemon.h"
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>

static bool lab_marker(const char *path)
{
    const char expected[]="K2-SCRIBBLER-DISPOSABLE-LAB-V1\n";
    char actual[sizeof(expected)]={0};
    struct stat st;
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0) return false;
    bool ok=fstat(fd,&st)==0 && S_ISREG(st.st_mode) && st.st_nlink==1 &&
       (st.st_uid==0 || st.st_uid==geteuid()) && !(st.st_mode&0077) &&
       read(fd,actual,sizeof(actual))==(ssize_t)(sizeof(expected)-1) &&
       !memcmp(actual,expected,sizeof(expected)-1);
    close(fd);
    return ok;
}

int main(int argc, char **argv)
{
    // Every log sink is best-effort, including a closed inherited stderr
    // before the optional persistent logger initializes.
    if(signal(SIGPIPE,SIG_IGN)==SIG_ERR)return 2;
    if(argc<4 || (strcmp(argv[1],"--serve") &&
                   strcmp(argv[1],"--lab-read-only") &&
                   strcmp(argv[1],"--emulator-protocol"))) {
        fprintf(stderr,"usage: %s --serve|--lab-read-only|--emulator-protocol TTY PRIVATE_SOCKET "
                "[--quiet-us 0..8000] [--emulator-model plus|pro|base] [--ready-fd FD] [--synthetic-pty|--scribbler-lab-marker PATH] --policy PATH [--readiness-policy PATH] [--diagnostic-trace] [--log-file PATH]\n",argv[0]);
        return 2;
    }
    unsigned long quiet_us=8000;
    int ready_fd=-1;
    uint8_t expected_motors=0,expected_belts=0;
    bool production=!strcmp(argv[1],"--serve");
    bool protocol=production||!strcmp(argv[1],"--emulator-protocol");
    bool synthetic_pty=false,host_pty_test=false,model_selected=false,diagnostics=false;
    const char *marker=NULL, *policy_path=NULL, *log_path=NULL,*readiness_path=NULL;
    for(int i=4;i<argc;i+=2) {
        if(!strcmp(argv[i],"--diagnostic-trace")) { diagnostics=true; i--; continue; }
        if(!production && !strcmp(argv[i],"--host-pty-test") && !strncmp(argv[2],"/dev/pts/",9)) {
            host_pty_test=true; i--; continue;
        }
        if(!production && !strcmp(argv[i],"--synthetic-pty") &&
           !strncmp(argv[2],"/dev/pts/",9)) {
            synthetic_pty=true;
            i--;
            continue;
        }
        if(i+1==argc) return 2;
        if(!production && !strcmp(argv[i],"--scribbler-lab-marker")) marker=argv[i+1];
        else if(!strcmp(argv[i],"--log-file")) {
            if(log_path)return 2;
            log_path=argv[i+1];
        } else if(!strcmp(argv[i],"--policy")) {
            if(policy_path)return 2;
            policy_path=argv[i+1];
        } else if(!strcmp(argv[i],"--readiness-policy")) {
            if(readiness_path)return 2;
            readiness_path=argv[i+1];
        } else if(!strcmp(argv[i],"--ready-fd")) {
            char *end;
            errno=0;
            long fd=strtol(argv[i+1],&end,10);
            if(ready_fd>=0 || errno || *end || !argv[i+1][0] || fd<3 || fd>INT_MAX)return 2;
            ready_fd=(int)fd;
        } else if(!strcmp(argv[i],"--quiet-us")) {
            /* Physical guard is a protocol constraint, not a readiness sleep. */
            if(production)return 2;
            char *end;
            errno=0;
            quiet_us=strtoul(argv[i+1],&end,10);
            if(errno||*end||!argv[i+1][0]||quiet_us>8000) return 2;
        } else if(!production && protocol && !model_selected &&
                  !strcmp(argv[i],"--emulator-model")) {
            model_selected=true;
            if(!strcmp(argv[i+1],"plus")) {
                expected_motors=15;
                expected_belts=3;
            } else if(!strcmp(argv[i+1],"pro")) {
                expected_motors=3;
                expected_belts=0;
            } else if(!production && !strcmp(argv[i+1],"base")) {
                // No reviewed installable Base Klipper profile: retain
                // only typed read-only observation, never infer Pro axes.
                expected_motors=0;
                expected_belts=0;
            }
            else return 2;
        } else return 2;
    }
    if(ready_fd>=0) {
        /* Generic supervisor readiness channel, not an installed service
         * convention. Never block or write into an arbitrary regular file. */
        struct stat st;
        int flags=fcntl(ready_fd,F_GETFL);
        if(flags<0 || (flags&O_ACCMODE)==O_RDONLY ||
           fstat(ready_fd,&st)<0 || (!S_ISFIFO(st.st_mode) && !S_ISSOCK(st.st_mode)) ||
           fcntl(ready_fd,F_SETFL,flags|O_NONBLOCK)<0 ||
           fcntl(ready_fd,F_SETFD,FD_CLOEXEC)<0) return 2;
    }
    if(!production && !synthetic_pty && !host_pty_test && (!marker || !lab_marker(marker))) {
        fprintf(stderr,"Explicit disposable Scribbler lab attestation required.\n");
        return 2;
    }
    if(!policy_path && (synthetic_pty || host_pty_test)) policy_path=getenv("K2_BUS_POLICY");
    struct recovery_policy policy;
    if(!recovery_policy_load(policy_path,&policy)) {
        fprintf(stderr,"Invalid or missing recovery policy; UART not opened.\n");
        return 2;
    }
    if(!readiness_path && !production) readiness_path=getenv("K2_BUS_READINESS_POLICY");
    uint32_t driver_ready_ms=0,cfs_ready_ms=0;
    if((production || readiness_path) && !readiness_policy_load(readiness_path,&driver_ready_ms,&cfs_ready_ms)) {
        fprintf(stderr,"Invalid or missing readiness policy; UART not opened.\n");
        return 2;
    }
    struct bus_logger logger,trace_sink;
    bool logging=log_path && bus_logger_start(&logger,log_path);
    diagnostics=diagnostics || ((synthetic_pty || host_pty_test) &&
        getenv("K2_BUS_TRACE") && !strcmp(getenv("K2_BUS_TRACE"),"1"));
    bool trace_requested=!logging || diagnostics;
    bool trace_ready=trace_requested && bus_logger_stream_start(&trace_sink,STDERR_FILENO);
    if(log_path && !logging && trace_ready) {
        static const char message[]="k2-bus event=log_sink_unavailable; explicit sink rejected, summary stderr only.\n";
        bus_logger_write(&trace_sink,message,sizeof(message)-1);
    }
    struct bus bus;
    if(!bus_init(&bus,argv[2],argv[3],(uint64_t)quiet_us*1000, protocol,expected_motors,expected_belts,synthetic_pty,model_selected,production)) {
        int error=errno;char message[128];
        int n=snprintf(message,sizeof(message),"k2-bus event=transport_init_failed errno=%d\n",error);
        if(n>0 && (size_t)n<sizeof(message)) {
            if(logging)bus_logger_terminal(&logger,message,(size_t)n);
            if(trace_ready)bus_logger_terminal(&trace_sink,message,(size_t)n);
        }
        bus_close(&bus);
        bus_logger_close_pair(logging?&logger:NULL,trace_ready?&trace_sink:NULL);
        return 1;
    }
    bus.recovery=policy;
    bus.motor_xy_driver_ready_ms=driver_ready_ms;
    bus.cfs_topology_ready_ms=cfs_ready_ms;
    bus.logger=logging?&logger:NULL;
    bus.trace_logger=trace_ready?&trace_sink:NULL;
    bus.log_requested=log_path!=NULL;bus.trace_requested=trace_requested;
    bus.diagnostic_trace=diagnostics;
    int result=bus_run(&bus,ready_fd);
    bus_close(&bus);
    bus_logger_close_pair(logging?&logger:NULL,trace_ready?&trace_sink:NULL);
    return result;
}
