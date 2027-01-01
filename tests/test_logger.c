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
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <grp.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>

static void write_file(const char *path,const char *data)
{
    int fd=open(path,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0640);
    assert(fd>=0&&write(fd,data,strlen(data))==(ssize_t)strlen(data));close(fd);
}
static void days_ago(unsigned d,char out[11],struct timespec ts[2])
{
    time_t now=time(NULL)-(time_t)d*86400;struct tm day;
    assert(localtime_r(&now,&day));assert(strftime(out,11,"%Y-%m-%d",&day)==10);
    ts[0]=ts[1]=(struct timespec){.tv_sec=now};
}
/* Effective x-only ancestor matches UID410's access to another owner's
 * 0751 directory. Run unprivileged so the negative read check is genuine. */
static void test_search_only_ancestor(void)
{
    if(geteuid()==0)return;
    char dir[]="/tmp/k2-bus-logger-search-XXXXXX";
    assert(mkdtemp(dir));
    char ancestor[256],child[256],path[256],link[256],linkpath[256];
    assert(snprintf(ancestor,sizeof(ancestor),"%s/ancestor",dir)>0);
    assert(snprintf(child,sizeof(child),"%s/logs",ancestor)>0);
    assert(mkdir(ancestor,0700)==0 && mkdir(child,0700)==0);
    assert(snprintf(path,sizeof(path),"%s/k2-hardware-bus.log",child)>0);
    assert(snprintf(link,sizeof(link),"%s/link",dir)>0);
    assert(snprintf(linkpath,sizeof(linkpath),"%s/logs/k2-hardware-bus.log",link)>0);
    assert(symlink(ancestor,link)==0);
    assert(chmod(ancestor,0100)==0);
    int fd=open(ancestor,O_RDONLY|O_DIRECTORY);
    assert(fd<0);
    struct bus_logger log;
    assert(bus_logger_start(&log,path));
    bus_logger_write(&log,"search-only ancestor\n",21);
    bus_logger_close(&log);
    assert(!log.running && !atomic_load(&log.dropped));
    char buf[64]={0};fd=open(path,O_RDONLY);
    assert(fd>=0 && read(fd,buf,sizeof(buf))==21);close(fd);
    assert(!strcmp(buf,"search-only ancestor\n"));
    assert(!bus_logger_start(&log,linkpath)); // intermediate symlink
    assert(chmod(child,0300)==0);
    assert(!bus_logger_start(&log,path)); // final read required for rotation
    assert(chmod(child,0700)==0 && chmod(ancestor,0700)==0);
    assert(unlink(path)==0 && unlink(link)==0 && rmdir(child)==0 &&
           rmdir(ancestor)==0 && rmdir(dir)==0);
}

/* Run explicitly inside a disposable user namespace with mapped UID/GID
 * 410, 411 and 415: exact production owner/group/mode and child user. */
static void test_exact_namespace_permissions(void)
{
    assert(geteuid()==0);
    char dir[]="/tmp/k2-bus-logger-ns-XXXXXX";
    assert(mkdtemp(dir));
    char ancestor[256],child[256],path[256],backup[256],older[256],date[11];
    struct timespec ts[2];
    assert(snprintf(ancestor,sizeof(ancestor),"%s/.k2-unlocked",dir)>0);
    assert(snprintf(child,sizeof(child),"%s/hardware-bus",ancestor)>0);
    assert(snprintf(path,sizeof(path),"%s/k2-hardware-bus.log",child)>0);
    days_ago(1,date,ts);assert(snprintf(backup,sizeof(backup),"%s.%s",path,date)>0);
    days_ago(2,date,ts);assert(snprintf(older,sizeof(older),"%s.%s",path,date)>0);
    assert(chmod(dir,0755)==0 && mkdir(ancestor,0700)==0 && mkdir(child,0700)==0);
    assert(chown(ancestor,0,411)==0 && chmod(ancestor,0751)==0);
    assert(chown(child,410,410)==0 && chmod(child,0750)==0);
    pid_t pid=fork();assert(pid>=0);
    if(!pid) {
        assert(setgroups(0,NULL)==0 && setgid(410)==0 && setuid(410)==0);
        assert(geteuid()==410 && getegid()==410);
        umask(0077); // installed service's actual private umask
        int fd=open(ancestor,O_RDONLY|O_DIRECTORY);
        assert(fd<0);
        // Existing 0600 current file rotates; pre-existing older backup
        // remains and becomes readable to the same support group.
        write_file(path,"previous day\n");
        days_ago(1,date,ts);assert(utimensat(AT_FDCWD,path,ts,0)==0);
        write_file(older,"older summary\n");
        struct stat st;
        assert(stat(path,&st)==0 && (st.st_mode&0777)==0600);
        assert(stat(older,&st)==0 && (st.st_mode&0777)==0600);
        struct bus_logger log;
        assert(bus_logger_start(&log,path));
        bus_logger_write(&log,"exact permissions\n",18);
        bus_logger_close(&log);
        assert(!log.running && !atomic_load(&log.dropped));
        _exit(0);
    }
    int status=0;assert(waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
    const char *paths[]={path,backup,older};
    const char *contents[]={"exact permissions\n","previous day\n","older summary\n"};
    for(unsigned i=0;i<3;i++) {
        struct stat st;assert(stat(paths[i],&st)==0 &&
            st.st_uid==410 && st.st_gid==410 && (st.st_mode&0777)==0640);
    }
    // Moonraker-like actual supplementary klipper group reads original
    // exact bytes, but cannot write the files or directory. Another
    // unrelated service UID without that group cannot open a summary.
    for(unsigned reader=0;reader<2;reader++) {
        pid=fork();assert(pid>=0);
        if(!pid) {
            gid_t groups[]={410,411,415};
            assert(setgroups(reader?0:3,reader?NULL:groups)==0);
            assert(setgid(reader?412:411)==0 && setuid(reader?412:411)==0);
            for(unsigned i=0;i<3;i++) {
                int fd=open(paths[i],O_RDONLY);
                if(reader) {assert(fd<0 && errno==EACCES);continue;}
                assert(fd>=0);char buf[32]={0};
                assert(read(fd,buf,sizeof(buf))==(ssize_t)strlen(contents[i]));close(fd);
                assert(!strcmp(buf,contents[i]));
                assert(open(paths[i],O_WRONLY)<0 && errno==EACCES);
            }
            _exit(0);
        }
        assert(waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
    }
    for(unsigned i=0;i<3;i++)assert(unlink(paths[i])==0);
    assert(rmdir(child)==0 && rmdir(ancestor)==0 && rmdir(dir)==0);
    puts("exact log permissions and supplementary-group read-only download passed");
}

int main(int argc,char **argv)
{
    if(argc==2 && !strcmp(argv[1],"--namespace-permissions")) {
        test_exact_namespace_permissions();
        return 0;
    }
    assert(argc==1);
    umask(0077);
    test_search_only_ancestor();
    char dir[]="/tmp/k2-bus-logger-XXXXXX";
    assert(mkdtemp(dir));
    char path[256],other[256],date[11];struct timespec ts[2];
    assert(snprintf(path,sizeof(path),"%s/k2-hardware-bus.log",dir)>0);
    write_file(path,"prior day\n");days_ago(1,date,ts);
    assert(utimensat(AT_FDCWD,path,ts,0)==0);
    for(unsigned i=2;i<=7;i++) {
        days_ago(i,date,ts);assert(snprintf(other,sizeof(other),"%s.%s",path,date)>0);write_file(other,"old\n");
    }
    struct bus_logger log;
    assert(bus_logger_start(&log,path));
    struct bus_logger competing;assert(!bus_logger_start(&competing,path));
    bus_logger_write(&log,"structured event\n",17);
    bus_logger_close(&log);
    assert(!log.running);
    int fd=open(path,O_RDONLY);assert(fd>=0);
    char buf[1024]={0};assert(read(fd,buf,sizeof(buf))==17);close(fd);
    assert(!memcmp(buf,"structured event\n",17));
    struct stat st;assert(stat(path,&st)==0 && (st.st_mode&0777)==0640);
    days_ago(1,date,ts);assert(snprintf(other,sizeof(other),"%s.%s",path,date)>0);
    fd=open(other,O_RDONLY);assert(fd>=0);memset(buf,0,sizeof(buf));assert(read(fd,buf,sizeof(buf))==10);close(fd);
    assert(!strcmp(buf,"prior day\n"));
    assert(stat(other,&st)==0 && (st.st_mode&0777)==0640);
    int backups=0;DIR *stream=opendir(dir);assert(stream);struct dirent *entry;
    while((entry=readdir(stream)))if(!strncmp(entry->d_name,"k2-hardware-bus.log.",20))backups++;
    closedir(stream);assert(backups==5);
    /* A filled queue/file must not block the transport; hard daily cap. */
    assert(bus_logger_start(&log,path));char line[640];memset(line,'x',sizeof(line));line[639]='\n';
    for(unsigned i=0;i<10000;i++)bus_logger_write(&log,line,sizeof(line));
    bus_logger_terminal(&log,"terminal fault\n",15);
    bus_logger_close(&log);assert(!log.running);
    assert(stat(path,&st)==0&&st.st_size<=1024*1024 && (st.st_mode&0777)==0640);
    assert(atomic_load(&log.dropped)>0);
    fd=open(path,O_RDONLY);assert(fd>=0&&lseek(fd,-15,SEEK_END)>=0);
    memset(buf,0,sizeof(buf));assert(read(fd,buf,15)==15);close(fd);
    assert(!strcmp(buf,"terminal fault\n"));
    fd=open(path,O_RDONLY);assert(fd>=0&&lseek(fd,-(off_t)sizeof(buf)+1,SEEK_END)>=0);
    memset(buf,0,sizeof(buf));assert(read(fd,buf,sizeof(buf)-1)==(ssize_t)sizeof(buf)-1);close(fd);
    char expected_drop[80];assert(snprintf(expected_drop,sizeof(expected_drop),"event=log_sink_final dropped=%llu",
        (unsigned long long)atomic_load(&log.dropped))>0);
    assert(strstr(buf,expected_drop));
    // Interrupted append below cap: retain complete line, never merge tail.
    write_file(path,"complete prior\nunterminated");
    assert(bus_logger_start(&log,path));bus_logger_terminal(&log,"fresh terminal\n",15);
    bus_logger_close(&log);assert(!log.running);
    fd=open(path,O_RDONLY);assert(fd>=0);memset(buf,0,sizeof(buf));
    assert(read(fd,buf,sizeof(buf)-1)>30);close(fd);
    assert(strstr(buf,"complete prior\n") && strstr(buf,"event=log_sink_final") && strstr(buf,"repaired_bytes=12") && strstr(buf,"fresh terminal\n"));
    // Repeated same-day startup after previous cap-full terminal must
    // preserve latest terminal and recent complete records within cap.
    fd=open(path,O_WRONLY|O_TRUNC);assert(fd>=0);
    char block[4096];for(unsigned i=0;i<sizeof(block);i+=16)memcpy(block+i,"prior log line!\n",16);
    for(unsigned i=0;i<256;i++)assert(write(fd,block,sizeof(block))==(ssize_t)sizeof(block));
    assert(write(fd,"partial",7)==7); // crash tail above cap before compaction
    close(fd);
    for(unsigned boot=0;boot<2;boot++) {
        assert(bus_logger_start(&log,path));
        const char *term=boot?"terminal retry2\n":"terminal retry1\n";
        bus_logger_terminal(&log,term,16);bus_logger_close(&log);assert(!log.running);
        assert(stat(path,&st)==0&&st.st_size<=1024*1024 && (st.st_mode&0777)==0640);
        fd=open(path,O_RDONLY);assert(fd>=0&&lseek(fd,-32,SEEK_END)>=0);
        memset(buf,0,sizeof(buf));assert(read(fd,buf,32)==32);close(fd);
        assert(!memcmp(buf+16,term,16));
        assert(atomic_load(&log.dropped)==0);if(!boot)assert(log.compacted_bytes>0);
        fd=open(path,O_RDONLY);assert(fd>=0&&lseek(fd,-(off_t)sizeof(buf)+1,SEEK_END)>=0);
        memset(buf,0,sizeof(buf));assert(read(fd,buf,sizeof(buf)-1)==(ssize_t)sizeof(buf)-1);close(fd);
        char expected_compaction[80];assert(snprintf(expected_compaction,sizeof(expected_compaction),"compacted_bytes=%llu",
            (unsigned long long)log.compacted_bytes)>0);
        assert(strstr(buf,expected_compaction));
    }
    // Revisited midnight date already backed up after RTC rollback/restart.
    days_ago(1,date,ts);assert(snprintf(other,sizeof(other),"%s.%s",path,date)>0);
    assert(utimensat(AT_FDCWD,path,ts,0)==0);
    assert(bus_logger_start(&log,path));assert(atomic_load(&log.rotation_conflicts)==1);
    bus_logger_terminal(&log,"clock conflict\n",15);bus_logger_close(&log);assert(!log.running);
    fd=open(other,O_RDONLY);assert(fd>=0);memset(buf,0,sizeof(buf));assert(read(fd,buf,sizeof(buf))==10);close(fd);
    assert(!strcmp(buf,"prior day\n"));
    fd=open(path,O_RDONLY);assert(fd>=0&&lseek(fd,-15,SEEK_END)>=0);
    memset(buf,0,sizeof(buf));assert(read(fd,buf,15)==15);close(fd);assert(!strcmp(buf,"clock conflict\n"));
    assert(unlink(path)==0);assert(symlink("missing",path)==0);
    assert(!bus_logger_start(&log,path));assert(unlink(path)==0);
    assert(snprintf(other,sizeof(other),"%s/private",dir)>0);
    write_file(other,"private\n");
    assert(link(other,path)==0);
    assert(!bus_logger_start(&log,path));
    assert(stat(other,&st)==0 && (st.st_mode&0777)==0600);
    assert(unlink(path)==0 && unlink(other)==0);
    stream=opendir(dir);assert(stream);
    while((entry=readdir(stream)))if(entry->d_name[0]!='.') {
        assert(snprintf(other,sizeof(other),"%s/%s",dir,entry->d_name)>0);
        assert(unlink(other)==0);
    }
    closedir(stream);assert(rmdir(dir)==0);
    puts("logger rotation, bounded writes, and symlink controls passed");
    return 0;
}
