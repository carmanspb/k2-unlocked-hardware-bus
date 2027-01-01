// SPDX-License-Identifier: GPL-3.0-or-later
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
bool recovery_policy_load(const char *path,struct recovery_policy *out)
{
    if(!path || !*path)return false;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)return false;
    struct stat st;
    char data[2049];size_t used=0;
    bool ok=fstat(fd,&st)==0 && S_ISREG(st.st_mode) && st.st_nlink==1 &&
            (st.st_uid==0 || st.st_uid==geteuid()) && !(st.st_mode&0022) &&
            st.st_size>0 && st.st_size<(off_t)sizeof(data);
    while(ok && used<sizeof(data)) {
        ssize_t n=read(fd,data+used,sizeof(data)-used);
        if(n<0 && errno==EINTR)continue;
        if(n<0){ok=false;break;}
        if(!n)break;
        used+=(size_t)n;
    }
    close(fd);
    if(!ok || used!=(size_t)st.st_size || used>=sizeof(data) ||
       memchr(data,0,used) || data[used-1]!='\n')return false;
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
