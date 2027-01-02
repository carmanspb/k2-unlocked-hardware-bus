// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#define _GNU_SOURCE
#include "recovery_policy.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>

/* Bounds are capabilities, not policy defaults. A configuration may disable
 * recovery, but cannot authorize an unqualified operation or extend time. */
static const struct { const char *name; uint8_t allowed; } classes[] = {
    [RECOVERY_MOTOR_READ]={"motor-read",RECOVERY_PREVALID},
    [RECOVERY_MOTOR_PROTECTION]={"motor-protection",RECOVERY_PREVALID},
    [RECOVERY_PERIODIC_PROTECTION]={"motor-periodic-protection",RECOVERY_PREVALID|RECOVERY_TRAILING_CRC|RECOVERY_FINITE_CHATTER},
    [RECOVERY_BELT_READ]={"belt-read",RECOVERY_PREVALID},
    [RECOVERY_SIDE_CACHE]={"side-cache",RECOVERY_PREVALID|RECOVERY_TRAILING_CRC|RECOVERY_FINITE_CHATTER},
    [RECOVERY_CFS_READ]={"cfs-read",RECOVERY_PREVALID},
    [RECOVERY_CFS_STATE]={"cfs-state",RECOVERY_PREVALID|RECOVERY_TRAILING_CRC|RECOVERY_FINITE_CHATTER},
    [RECOVERY_CFS_IDENTITY]={"cfs-identity",RECOVERY_PREVALID},
};
static bool parse_flags(char *value,uint8_t *out)
{
    uint8_t flags=0;
    if(!strcmp(value,"off")) {*out=0;return true;}
    while(*value) {
        char *comma=strchr(value,',');
        if(comma)*comma=0;
        uint8_t bit=!strcmp(value,"prevalid")?RECOVERY_PREVALID:
                    !strcmp(value,"complete-trailing-noise")?RECOVERY_TRAILING_CRC:
                    !strcmp(value,"finite-chatter")?RECOVERY_FINITE_CHATTER:0;
        if(!bit || (flags&bit))return false;
        flags|=bit;
        if(!comma)break;
        value=comma+1;
        if(!*value)return false;
    }
    if(!flags)return false;
    *out=flags;
    return true;
}
static bool read_policy(const char *path,char *data,size_t capacity,size_t *length)
{
    if(!path || !*path)return false;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)return false;
    struct stat st;
    size_t used=0;
    bool ok=fstat(fd,&st)==0 && S_ISREG(st.st_mode) && st.st_nlink==1 &&
            (st.st_uid==0 || st.st_uid==geteuid()) && !(st.st_mode&0022) &&
            st.st_size>0 && st.st_size<(off_t)capacity;
    while(ok && used<capacity) {
        ssize_t n=read(fd,data+used,capacity-used);
        if(n<0 && errno==EINTR)continue;
        if(n<0){ok=false;break;}
        if(!n)break;
        used+=(size_t)n;
    }
    close(fd);
    if(!ok || used!=(size_t)st.st_size || used>=capacity ||
       memchr(data,0,used) || data[used-1]!='\n')return false;
    data[used]=0;
    *length=used;
    return true;
}

bool recovery_policy_load(const char *path,struct recovery_policy *out)
{
    char data[2049];size_t used;
    if(!read_policy(path,data,sizeof(data),&used)) return false;
    uint64_t fingerprint=UINT64_C(14695981039346656037);
    for(size_t i=0;i<used;i++) fingerprint=(fingerprint^(uint8_t)data[i])*UINT64_C(1099511628211);
    data[used]=0;
    char *line=data;
    char *end=strchr(line,'\n');
    if(!end)return false;
    *end=0;
    if(strcmp(line,"version=1"))return false;
    line=end+1;
    unsigned seen=0;
    struct recovery_policy policy={.fingerprint=fingerprint};
    while(*line) {
        end=strchr(line,'\n');
        if(!end)return false;
        *end=0;
        char *eq=strchr(line,'=');
        if(!eq)return false;
        *eq=0;
        unsigned c;
        for(c=1;c<RECOVERY_CLASS_COUNT;c++)
            if(!strcmp(line,classes[c].name))break;
        if(c==RECOVERY_CLASS_COUNT || (seen&(1u<<c)) ||
           !parse_flags(eq+1,&policy.flags[c]) ||
           (policy.flags[c]&~classes[c].allowed))return false;
        seen|=1u<<c;
        line=end+1;
    }
    if(seen!=((1u<<RECOVERY_CLASS_COUNT)-2u))return false;
    *out=policy;
    return true;
}


static bool cutoff(const char *text,uint32_t low,uint32_t high,uint32_t *out)
{
    if(!*text) return false;
    uint32_t value=0;
    for(;*text;text++) {
        if(*text<'0'||*text>'9'||value>high) return false;
        value=value*10u+(uint32_t)(*text-'0');
    }
    if(value<low || value>high) return false;
    *out=value;
    return true;
}
bool readiness_policy_load(const char *path,uint32_t *xy,uint32_t *cfs)
{
    char data[160];size_t used;
    if(!read_policy(path,data,sizeof(data),&used)) return false;
    char *line=data,*end=strchr(line,'\n');
    if(!end)return false;
    *end=0;
    if(strcmp(line,"version=1"))return false;
    line=end+1;unsigned seen=0;
    uint32_t x=0,c=0;
    while(*line) {
        end=strchr(line,'\n');
        if(!end)return false;
        *end=0;
        char *eq=strchr(line,'=');
        if(!eq)return false;
        *eq=0;
        if(!strcmp(line,"motor_xy_driver_ready_ms")) {
            if((seen&1u)||!cutoff(eq+1,50,5000,&x))return false;
            seen|=1u;
        } else if(!strcmp(line,"cfs_topology_ready_ms")) {
            if((seen&2u)||!cutoff(eq+1,1,60000,&c))return false;
            seen|=2u;
        } else return false;
        line=end+1;
    }
    if(seen!=3)return false;
    *xy=x;*cfs=c;
    return true;
}
