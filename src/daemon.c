// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <sys/sysmacros.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef TIOCSERGETLSR
#define TIOCSERGETLSR 0x5459
#endif
#ifndef TIOCSER_TEMT
#define TIOCSER_TEMT 1
#endif

// Each epoll record identifies the accepted connection, not just its reusable slot.
uint64_t client_key(unsigned i, uint64_t generation)
{
    return (generation << 16) | ((uint64_t)i << 8) | EVENT_CLIENT;
}
static volatile sig_atomic_t stopping;
static void signal_stop(int sig) { (void)sig; stopping = 1; }

uint64_t mono_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

void bus_fault(struct bus *s,enum bus_fault_reason reason)
{
    if(s->healthy) {
        s->fault_reason=reason;
        if(s->lease.state!=WIRE_IDLE) {
            if(reason==FAULT_OWNER_LOST) s->lease.diagnostics.reasons|=DETAIL_OWNER;
            if(reason==FAULT_UNCLOSED_WIRE || reason==FAULT_TX_DEADLINE)
                s->lease.diagnostics.reasons|=DETAIL_CLOSURE;
        }
    }
    s->healthy=false;
}

/* Structured summary and explicit diagnostic trace share one nonblocking
 * sink. Repeated recoveries/deferrals/fences use logarithmic sampling;
 * full counters remain available via HEALTH. No raw payloads or UIDs. */
static bool sampled(uint64_t count)
{
    return count && !(count&(count-1));
}
static void log_event(const char *event,const struct bus *s,uint64_t id,
                      unsigned address,unsigned function,int outcome,
                      uint64_t count,uint64_t deadline,bool persistent,
                      unsigned op,bool lifecycle)
{
    if(!s->trace_logger && !s->logger)return;
    char buf[640];
    uint64_t now=mono_ns();
    uint32_t mask=0;
    for(unsigned i=1;i<RECOVERY_CLASS_COUNT;i++)mask|=(uint32_t)s->recovery.flags[i]<<((i-1)*3);
    int n=snprintf(buf,sizeof(buf),
        "k2-bus event=%s mono_ns=%llu job=%llu op=%u address=%u tx=%llu rx=%llu fn=%u lifecycle=%u outcome=%d reason=%u epoch=%llu deadline_ns=%llu invalid=%llu unmatched=%llu critical_age_ns=%llu ordinary_age_ns=%llu count=%llu build=%s abi=4 policy_version=1 policy_fnv64=%016llx policy_mask=%06x log_drops=%llu rotation_conflicts=%llu event_conflicts=%llu request_refusals=%llu\n",
        event,(unsigned long long)now,(unsigned long long)id,
        op,address,(unsigned long long)s->tx_count,
        (unsigned long long)s->rx_count,function,(unsigned)lifecycle,
        outcome,(unsigned)s->fault_reason,(unsigned long long)s->epoch,
        (unsigned long long)deadline,(unsigned long long)s->invalid_count,
        (unsigned long long)s->unmatched_count,(unsigned long long)s->max_critical_queue_ns,
        (unsigned long long)s->max_ordinary_queue_ns,(unsigned long long)count,
        K2_BUS_BUILD_ID,(unsigned long long)s->recovery.fingerprint,(unsigned)mask,
        (unsigned long long)(s->logger?atomic_load_explicit(&s->logger->dropped,memory_order_relaxed):0),
        (unsigned long long)(s->logger?atomic_load_explicit(&s->logger->rotation_conflicts,memory_order_relaxed):0),
        (unsigned long long)s->event_conflicts,(unsigned long long)s->request_refusals);
    // Large lifetime counters may exceed the standard record width. Do
    // not silently lose the terminal receipt: keep exact essential fields
    // in the same bounded record and mark the omitted diagnostics.
    if(n>=(int)sizeof(buf)) {
        n=snprintf(buf,sizeof(buf),
            "k2-bus event=%s mono_ns=%llu epoch=%llu job=%llu address=%u fn=%u outcome=%d reason=%u tx=%llu rx=%llu invalid=%llu unmatched=%llu event_conflicts=%llu request_refusals=%llu build=%s abi=4 summary_truncated=1\n",
            event,(unsigned long long)now,(unsigned long long)s->epoch,
            (unsigned long long)id,address,function,outcome,(unsigned)s->fault_reason,
            (unsigned long long)s->tx_count,(unsigned long long)s->rx_count,
            (unsigned long long)s->invalid_count,(unsigned long long)s->unmatched_count,
            (unsigned long long)s->event_conflicts,(unsigned long long)s->request_refusals,
            K2_BUS_BUILD_ID);
    }
    if(n<=0 || n>=(int)sizeof(buf)) {
        if(persistent)bus_logger_reject_format(s->logger);
        if(!s->logger || s->diagnostic_trace)bus_logger_reject_format(s->trace_logger);
        return;
    }
    {
        if(persistent && s->logger) {
            if(!strcmp(event,"transport_fault") || !strcmp(event,"stopped"))
                bus_logger_terminal(s->logger,buf,(size_t)n);
            else bus_logger_write(s->logger,buf,(size_t)n);
        }
        if(s->trace_logger && (!s->logger || s->diagnostic_trace)) {
            if(!strcmp(event,"transport_fault") || !strcmp(event,"stopped"))
                bus_logger_terminal(s->trace_logger,buf,(size_t)n);
            else bus_logger_write(s->trace_logger,buf,(size_t)n);
        }
    }
}
static uint64_t recovery_event_count(const char *event,const struct bus *s)
{
    if(!strcmp(event,"read_recovered_complete_trailing_crc"))return s->trailing_crc_closed;
    if(!strcmp(event,"read_recovered_in_owned_lease"))return s->read_recovered;
    if(!strcmp(event,"read_chatter_closed_before_original_deadline"))return s->finite_chatter_closed;
    return 0;
}

bool trace_recovery_selected(const struct bus *s)
{
    const struct lease *l=&s->lease;
    return (l->rx_corruption && (s->diagnostic_trace ||
             sampled(recovery_event_count(l->post_reply_crc_noise?
              "read_recovered_complete_trailing_crc":"read_recovered_in_owned_lease",s)))) ||
           (l->held_for_unrelated && (s->diagnostic_trace ||
             sampled(recovery_event_count("read_chatter_closed_before_original_deadline",s))));
}

void trace(const char *event,const struct bus *s)
{
    uint64_t count=recovery_event_count(event,s);
    bool summary=!strcmp(event,"transport_ready") || !strcmp(event,"stopped") ||
                 !strcmp(event,"transport_fault") || !strcmp(event,"lease_problem");
    if(!s->diagnostic_trace && !summary && !sampled(count))return;
    bool idle_fault=!strcmp(event,"transport_fault") && s->lease.state==WIRE_IDLE;
    log_event(event,s,idle_fault?0:s->lease.id,idle_fault?0:s->lease.op.address,
              !idle_fault && s->lease.tx.len>=5?s->lease.tx.bytes[4]:0,
              sampled(count)?(int)s->lease.outcome:-1,
              count,idle_fault?0:s->lease.deadline,summary||sampled(count),
              idle_fault?0:(unsigned)s->lease.op.op,!idle_fault&&s->lease.lifecycle);
}
void trace_diagnostic_bytes(const struct bus *s,const char *buf,size_t n)
{
    if(s->diagnostic_trace && s->trace_logger)bus_logger_write(s->trace_logger,buf,n);
}
void trace_request(const char *event,const struct bus *s,uint64_t id,
                   const struct k2_work *w,unsigned outcome,uint64_t count)
{
    if(!s->diagnostic_trace && !sampled(count))return;
    log_event(event,s,id,w->request.frame.bytes[1],w->request.frame.bytes[4],(int)outcome,count,0,sampled(count),0,false);
}

static long long since_us(uint64_t base,uint64_t when)
{
    if(!when) return -1;
    return (long long)((when>=base?when-base:0)/1000u);
}

static void detail_bytes(const struct bus *s,const char *buf,int n,size_t cap)
{
    if(n<=0 || (size_t)n>=cap) {
        bus_logger_reject_format(s->logger);
        if(!s->logger || s->diagnostic_trace)bus_logger_reject_format(s->trace_logger);
        return;
    }
    if(s->logger) bus_logger_write(s->logger,buf,(size_t)n);
    if(s->trace_logger && (!s->logger || s->diagnostic_trace))
        bus_logger_write(s->trace_logger,buf,(size_t)n);
}

void trace_event_conflict(const struct bus *s,const struct client *c,
                          const struct pending_work *p,uint64_t now)
{
    if(!s->diagnostic_trace && !sampled(s->event_conflicts))return;
    if(!s->logger && !s->trace_logger)return;
    const struct lease *l=&s->lease;
    char buf[640];
    int n=snprintf(buf,sizeof(buf),
        "k2-bus event=event_verification_conflict mono_ns=%llu epoch=%llu gen=%llu job=%llu address=%u fn=%u status=%u no_tx=1 count=%llu blocker_job=%llu blocker_gen=%llu blocker_address=%u blocker_fn=%u blocker_family=%u blocker_stage=%u blocker_state=%u blocker_session=%llu blocker_deadline_ns=%llu blocker_elapsed_us=%lld blocker_reply=%u\n",
        (unsigned long long)now,(unsigned long long)s->epoch,(unsigned long long)c->generation,
        (unsigned long long)p->id,(unsigned)p->work.request.frame.bytes[1],
        (unsigned)p->work.request.frame.bytes[4],(unsigned)IPC_LEASE_CONFLICT,
        (unsigned long long)s->event_conflicts,(unsigned long long)l->id,
        (unsigned long long)l->generation,(unsigned)l->op.address,
        (unsigned)l->tx.bytes[4],(unsigned)l->work.family,(unsigned)(l->work.family==FAMILY_CFS?l->work.device.cfs.stage_or_phase:0),
        (unsigned)l->state,(unsigned long long)l->work.request.token,
        (unsigned long long)l->deadline,since_us(l->tx_start,now),(unsigned)l->got_reply);
    detail_bytes(s,buf,n,sizeof(buf));
}

void trace_completion(const struct bus *s,uint64_t id,enum ipc_status status)
{
    const struct lease *l=&s->lease;
    if(status==IPC_OK && !l->diagnostics.emitted)return;
    if(!s->logger && !s->trace_logger)return;
    char buf[640];
    int n=snprintf(buf,sizeof(buf),
        "k2-bus event=request_completion epoch=%llu gen=%llu job=%llu address=%u fn=%u status=%u tx_bytes=%zu tx_verified=%u\n",
        (unsigned long long)s->epoch,(unsigned long long)l->generation,(unsigned long long)id,
        (unsigned)l->op.address,l->tx.len>=5?(unsigned)l->tx.bytes[4]:0u,(unsigned)status,
        l->written,(unsigned)l->tx_verified);
    detail_bytes(s,buf,n,sizeof(buf));
}

void trace_readiness(const struct bus *s,uint64_t id,uint64_t generation,
                     uint64_t deadline,const char *scope,unsigned address,enum ipc_status status)
{
    if(!s->logger && !s->trace_logger)return;
    char buf[320];
    int n=snprintf(buf,sizeof(buf),
        "k2-bus event=readiness_completion mono_ns=%llu epoch=%llu gen=%llu job=%llu scope=%s address=%u status=%u deadline_ns=%llu\n",
        (unsigned long long)mono_ns(),(unsigned long long)s->epoch,
        (unsigned long long)generation,(unsigned long long)id,scope,address,
        (unsigned)status,(unsigned long long)deadline);
    detail_bytes(s,buf,n,sizeof(buf));
}

void trace_refusal(struct bus *s,unsigned owner,uint64_t id,const struct k2_work *w,
                   enum ipc_status status,enum refusal_reason reason,uint64_t observed_ns)
{
    static const char *const names[REFUSAL_REASON_COUNT]={
        [REFUSAL_QUEUED_SCOPE_OR_FENCE]="queued_scope_or_fence",
        [REFUSAL_IDLE_LINE_BUSY]="idle_line_busy",
        [REFUSAL_STALE_OR_FENCED_EVENT]="stale_or_fenced_event",
        [REFUSAL_CRITICAL_QUEUE_DEADLINE]="critical_queue_deadline",
        [REFUSAL_QUEUE_EXPIRED]="queue_expired",
        [REFUSAL_INVALID_DESCRIPTOR]="invalid_descriptor",
        [REFUSAL_IDLE_AUTHORITY_OR_SESSION]="idle_authority_or_session",
        [REFUSAL_FENCED_KEY]="fenced_key",
        [REFUSAL_SCOPE_OR_AUTHORITY]="scope_or_authority",
        [REFUSAL_IDLE_MUTATION_OR_SESSION]="idle_mutation_or_session",
        [REFUSAL_IDLE_WIRE_BUSY]="idle_wire_busy",
        [REFUSAL_EXISTING_JOB]="existing_job",
        [REFUSAL_QUEUE_FULL]="queue_full",
    };
    if((unsigned)reason>=REFUSAL_REASON_COUNT)return;
    unsigned critical=w && w->critical?1u:0u;
    if(s->request_refusals<UINT64_MAX)++s->request_refusals;
    uint64_t *count=&s->refusal_by_cause[reason][critical];
    if(*count<UINT64_MAX)++*count;
    if((status!=IPC_FAULT && !s->diagnostic_trace && !sampled(*count)) || (!s->logger&&!s->trace_logger))return;
    uint64_t observed=observed_ns?observed_ns:mono_ns();
    const struct client *c=&s->clients[owner];
    const struct lease *l=&s->lease;bool active=l->state!=WIRE_IDLE;
    char buf[640];
    int n=snprintf(buf,sizeof(buf),
        "k2-bus event=request_refused mono_ns=%llu epoch=%llu gen=%llu job=%llu address=%u fn=%u status=%u no_tx=1 cause=%s critical=%u cause_count=%llu count=%llu revision=%llu motor_gen=%llu cfs_gen=%llu session=%llu active_job=%llu active_gen=%llu active_address=%u active_fn=%u active_state=%u active_deadline_ns=%llu\n",
        (unsigned long long)observed,(unsigned long long)s->epoch,(unsigned long long)c->generation,(unsigned long long)id,
        w?(unsigned)w->request.frame.bytes[1]:0u,w?(unsigned)w->request.frame.bytes[4]:0u,
        (unsigned)status,names[reason],critical,(unsigned long long)*count,(unsigned long long)s->request_refusals,(unsigned long long)c->context.revision,
        (unsigned long long)c->context.motor_generation,(unsigned long long)c->context.cfs_generation,
        (unsigned long long)(w?w->request.token:0),
        (unsigned long long)(active?l->id:0),(unsigned long long)(active?l->generation:0),
        active?(unsigned)l->op.address:0u,active && l->tx.len>=5?(unsigned)l->tx.bytes[4]:0u,
        (unsigned)l->state,(unsigned long long)(active?l->deadline:0));
    detail_bytes(s,buf,n,sizeof(buf));
}

void trace_lease_detail(struct bus *s,bool terminal)
{
    struct lease *l=&s->lease;
    struct lease_diagnostics *d=&l->diagnostics;
    if(l->state==WIRE_IDLE || d->emitted || (!s->logger&&!s->trace_logger)) return;
    d->emitted=true;
    char buf[640];
    const uint16_t *c=d->counts;
    int n=snprintf(buf,sizeof(buf),
        "k2-bus event=lease_detail epoch=%llu gen=%llu job=%llu task=%llu start_ns=%llu "
        "address=%u fn=%u state=%u outcome=%d fault=%u disposition=%s detail=%x cancelled=%u "
        "tx_bytes=%zu tx_verified=%u partial_bytes=%u reply_status=%d "
        "first_rx_us=%lld last_rx_us=%lld tx_closed_us=%lld first_match_us=%lld "
        "crc=%u framing=%u noise=%u partial_expired=%u unmatched=%u duplicate=%u late=%u "
        "post_close=%u rejected=%u conflict=%u foreign_event=%u overflow=%x\n",
        (unsigned long long)s->epoch,(unsigned long long)l->generation,
        (unsigned long long)l->id,(unsigned long long)l->lifecycle_id,
        (unsigned long long)l->tx_start,(unsigned)l->op.address,
        l->tx.len>=5?(unsigned)l->tx.bytes[4]:0u,(unsigned)l->state,
        terminal?(int)l->outcome:-1,(unsigned)s->fault_reason,terminal?"terminal":"aborted",d->reasons,(unsigned)l->cancelled,
        l->written,(unsigned)l->tx_verified,(unsigned)s->parser.partial.len,
        d->first_match?(l->lifecycle?(s->cfs.got_reply &&
            s->cfs.task.wire.kind!=CFS_DISCOVERY_COLLECTION?(int)s->cfs.first_reply.bytes[3]:-1):
            (int)l->response.bytes[3]):-1,
        since_us(l->tx_start,d->first_rx),since_us(l->tx_start,d->last_rx),
        since_us(l->tx_start,l->rx_start),since_us(l->tx_start,d->first_match),
        (unsigned)c[OBS_CRC],(unsigned)c[OBS_FRAMING],(unsigned)c[OBS_NOISE],
        (unsigned)c[OBS_PARTIAL],(unsigned)c[OBS_UNMATCHED],(unsigned)c[OBS_DUPLICATE],
        (unsigned)c[OBS_LATE],(unsigned)c[OBS_POST_CLOSE],(unsigned)c[OBS_REJECTED],
        (unsigned)c[OBS_CONFLICT],(unsigned)c[OBS_FOREIGN_EVENT],(unsigned)d->overflow);
    detail_bytes(s,buf,n,sizeof(buf));
    if(l->generic && (l->rx_corruption || l->held_for_unrelated)) {
        unsigned mode=(l->rx_corruption?(l->post_reply_crc_noise?RECOVERY_TRAILING_CRC:RECOVERY_PREVALID):0u) |
                      (l->held_for_unrelated?RECOVERY_FINITE_CHATTER:0u);
        n=snprintf(buf,sizeof(buf),
          "k2-bus event=lease_recovery_detail epoch=%llu gen=%llu job=%llu disposition=%s outcome=%d policy_class=%u policy_flags=%u mode=%u first_bad_us=%lld last_bad_us=%lld deadline_ns=%llu session=%llu revision=%llu\n",
          (unsigned long long)s->epoch,(unsigned long long)l->generation,(unsigned long long)l->id,
          terminal?"terminal":"aborted",terminal?(int)l->outcome:-1,(unsigned)l->work.recovery_class,
          (unsigned)s->recovery.flags[l->work.recovery_class],mode,since_us(l->tx_start,d->first_bad),
          since_us(l->tx_start,d->last_bad),(unsigned long long)l->deadline,
          (unsigned long long)l->work.request.token,(unsigned long long)l->admitted_context.revision);
        detail_bytes(s,buf,n,sizeof(buf));
    }
}

bool watch(struct bus *s, int fd, uint32_t ev, uint64_t key, int op)
{
    struct epoll_event e = { .events = ev, .data.u64 = key };
    return epoll_ctl(s->ep, op, fd, &e) == 0;
}

void set_timer(struct bus *s, uint64_t when)
{
    struct itimerspec its = {0};
    if (when) {
        its.it_value.tv_sec = (time_t)(when / UINT64_C(1000000000));
        its.it_value.tv_nsec = (long)(when % UINT64_C(1000000000));
    }
    if (timerfd_settime(s->timer, TFD_TIMER_ABSTIME, &its, NULL))
        bus_fault(s,FAULT_INTERNAL);
}

static int lock_device(const char *name,const char *socket_path,bool protocol)
{
    struct stat device, lock;
    if(stat(name,&device)<0 || !S_ISCHR(device.st_mode)) return -1;
    char path[96];
    int n=snprintf(path,sizeof(path),"/tmp/k2-bus-device-%u-%u.lock",
                   major(device.st_rdev),minor(device.st_rdev));
    if(n<0 || n>=(int)sizeof(path)) return -1;
    int fd=open(path,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0) return -1;
    if(fstat(fd,&lock)<0 || !S_ISREG(lock.st_mode) ||
       lock.st_uid!=geteuid() || lock.st_nlink!=1 ||
       (lock.st_mode&0077) || flock(fd,LOCK_EX|LOCK_NB)<0) {
        close(fd); return -1;
    }
    if(protocol) {
        // Keep journal ownership bound to the canonical device even
        // across a process crash. A disposable PTY may be recycled after
        // its entire prior temporary runtime is removed; physical device
        // handoff never receives this test-only exception.
        char previous[108]={0};
        ssize_t count=pread(fd,previous,sizeof(previous)-1,0);
        if(count<0 || (count==(ssize_t)sizeof(previous)-1)) {close(fd);return -1;}
        if(count>0 && !strcmp(previous,socket_path)) {
            char established[120];
            int m=snprintf(established,sizeof(established),"%s.lease",previous);
            struct stat old;
            if(m<0 || m>=(int)sizeof(established) ||
               lstat(established,&old)<0 || !S_ISREG(old.st_mode)) {
                close(fd);errno=EUCLEAN;return -1;
            }
        }
        if(count>0 && strcmp(previous,socket_path)) {
            char old_journal[120];
            int m=snprintf(old_journal,sizeof(old_journal),"%s.lease",previous);
            struct stat old;
            if(m<0 || m>=(int)sizeof(old_journal) ||
               (lstat(old_journal,&old)==0) || errno!=ENOENT ||
               strncmp(name,"/dev/pts/",9)) {
                close(fd);errno=EBUSY;return -1;
            }
        }
        size_t length=strlen(socket_path);
        if((count==0 || strcmp(previous,socket_path)) &&
           (length>=sizeof(previous) || ftruncate(fd,0)<0 ||
           pwrite(fd,socket_path,length,0)!=(ssize_t)length)) {
            close(fd);return -1;
        }
    }
    return fd;
}

bool uart_closed(const struct bus *s)
{
    int flags=0,pending=0;
    return !s->parser.partial.len &&
        ioctl(s->uart,TIOCSERGETLSR,&flags)==0 && (flags&TIOCSER_TEMT) &&
        ioctl(s->uart,FIONREAD,&pending)==0 && !pending;
}

static int open_uart(const char *name,bool strict_temt)
{
    int fd = open(name, O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC | (strict_temt?O_NOFOLLOW:0));
    if (fd < 0) return -1;
    struct termios tty;
    if (ioctl(fd, TIOCEXCL) < 0 || tcgetattr(fd, &tty) < 0) goto fail;
    if(strict_temt) {
        int flags=0;
        if(ioctl(fd,TIOCSERGETLSR,&flags)<0)goto fail;
        if(!(flags&TIOCSER_TEMT)) {errno=EBUSY;goto fail;}
    }
    cfmakeraw(&tty);
    tty.c_cflag = (tty.c_cflag & ~(PARENB | CSTOPB | CSIZE | CRTSCTS | HUPCL))
        | CS8 | CLOCAL | CREAD;
    tty.c_cc[VMIN] = 1;
    tty.c_cc[VTIME] = 0;
    if (cfsetispeed(&tty, B230400) || cfsetospeed(&tty, B230400) ||
        tcsetattr(fd, TCSANOW, &tty)) goto fail;
    // Do not flush a potentially late remote response and declare it absent.
    return fd;
fail:
    close(fd);
    return -1;
}

static bool trusted_socket_parent(const char *path)
{
    char copy[sizeof(((struct sockaddr_un *)0)->sun_path)];
    if(strlen(path)>=sizeof(copy) || path[0]!='/') return false;
    strcpy(copy,path);
    char *sep=strrchr(copy,'/');
    if(!sep || sep==copy) return false;
    *sep='\0';
    struct stat st;
    if(lstat(copy,&st)<0 || !S_ISDIR(st.st_mode) ||
       (st.st_uid!=geteuid() && st.st_uid!=0) || (st.st_mode&0022)) return false;
    return true;
}

static bool unlink_stale_socket(const struct sockaddr_un *addr)
{
    struct stat before,after;
    const char *path=addr->sun_path;
    if(lstat(path,&before)<0 || !S_ISSOCK(before.st_mode) ||
       before.st_uid!=geteuid()) return false;
    int probe=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
    if(probe<0) return false;
    int r=connect(probe,(const struct sockaddr *)addr,sizeof(*addr));
    int error=errno;
    close(probe);
    if(r==0 || error!=ECONNREFUSED || lstat(path,&after)<0 ||
       before.st_ino!=after.st_ino || before.st_dev!=after.st_dev) return false;
    return unlink(path)==0;
}

static int local_socket(const char *path)
{
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof(addr.sun_path)) { errno = ENAMETOOLONG; return -1; }
    if(!trusted_socket_parent(path)) {errno=EACCES;return -1;}
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    strcpy(addr.sun_path, path);
    mode_t mask = umask(0077);
    int ret = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    if(ret<0 && errno==EADDRINUSE && unlink_stale_socket(&addr))
        ret=bind(fd,(struct sockaddr *)&addr,sizeof(addr));
    umask(mask);
    if (ret < 0) { close(fd); return -1; }
    if (listen(fd, MAX_CLIENTS) < 0) { close(fd); unlink(path); return -1; }
    return fd;
}

bool bus_init(struct bus *s, const char *tty, const char *socket_path, uint64_t quiet_ns, bool protocol_mode, uint8_t expected_motors, uint8_t expected_belts, bool synthetic_pty, bool capabilities_bound, bool strict_temt)
{
    *s = (struct bus){ .ep = -1, .listener = -1, .uart = -1, .timer = -1, .device_lock=-1,
                       .watchdog={.ping=-1,.ack=-1,.stop=-1}, .journal={.fd=-1}, .inventory_owner = -1, .uid = geteuid(), .healthy = true, .quiet_ns = quiet_ns, .protocol_mode=protocol_mode, .klipper_owner=-1, .expected_motors=expected_motors, .expected_belts=expected_belts, .synthetic_pty=synthetic_pty, .capabilities_bound=capabilities_bound, .fixture_capabilities=capabilities_bound, .strict_temt=strict_temt };
    for (unsigned i = 0; i < MAX_CLIENTS; i++) s->clients[i].fd = -1;
    if(getrandom(&s->epoch,sizeof(s->epoch),0)!=(ssize_t)sizeof(s->epoch) || !s->epoch) return false;
    if(!trusted_socket_parent(socket_path)) {errno=EACCES;return false;}
    s->device_lock=lock_device(tty,socket_path,true);
    if(s->device_lock<0) return false;
    if(!journal_open(&s->journal,socket_path,s->quarantine,
                                       &s->quarantine_count)) {
        errno=EUCLEAN;
        return false;
    }
    if ((s->ep = epoll_create1(EPOLL_CLOEXEC)) < 0 ||
        (s->timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC)) < 0 ||
        (s->uart = open_uart(tty,strict_temt)) < 0 ||
        (s->listener = local_socket(socket_path)) < 0)
        return false;
    struct stat endpoint;
    if(lstat(socket_path,&endpoint)<0 || !S_ISSOCK(endpoint.st_mode)) return false;
    strcpy(s->socket_path,socket_path);
    s->socket_device=endpoint.st_dev;
    s->socket_inode=endpoint.st_ino;
    s->last_activity = mono_ns();
    return watch(s, s->listener, EPOLLIN, EVENT_LISTENER, EPOLL_CTL_ADD) &&
        watch(s, s->uart, EPOLLIN | EPOLLERR | EPOLLHUP, EVENT_UART, EPOLL_CTL_ADD) &&
        watch(s, s->timer, EPOLLIN, EVENT_TIMER, EPOLL_CTL_ADD);
}

int bus_run(struct bus *s,int ready_fd)
{
    struct sigaction act={.sa_handler=signal_stop};
    sigemptyset(&act.sa_mask);
    sigaction(SIGINT,&act,NULL);sigaction(SIGTERM,&act,NULL);
    s->trace_enabled=s->trace_logger!=NULL;
    if(!watchdog_init(&s->watchdog) ||
       !watch(s,s->watchdog.ping,EPOLLIN,EVENT_WATCHDOG,EPOLL_CTL_ADD)) {
        bus_fault(s,FAULT_INTERNAL);
        trace("transport_fault",s);
        return 1;
    }
    trace("transport_ready",s);
    if(ready_fd>=0) {
        ssize_t n=write(ready_fd,"\n",1);
        close(ready_fd);
        if(n!=1) {
            bus_fault(s,FAULT_INTERNAL);
            trace("transport_fault",s);
            return 1;
        }
    }
    while(!stopping&&s->healthy) {
        tick(s,mono_ns());
        if(!s->healthy) break;
        struct epoll_event events[8];
        int n=epoll_wait(s->ep,events,8,-1);
        if(n<0&&errno==EINTR) continue;
        if(n<0) {bus_fault(s,FAULT_INTERNAL);break;}
        for(int i=0;i<n && s->healthy;i++) {
            uint64_t key=events[i].data.u64;
            uint32_t flags=events[i].events;
            if(key==EVENT_LISTENER) accept_client(s);
            else if(key==EVENT_WATCHDOG) watchdog_ack(&s->watchdog);
            else if(key==EVENT_TIMER) {
                uint64_t expired;
                ssize_t read_count = read(s->timer,&expired,sizeof(expired));
                if (read_count != (ssize_t)sizeof(expired) &&
                    !(read_count < 0 && (errno == EAGAIN || errno == EINTR)))
                    bus_fault(s,FAULT_INTERNAL);
            } else if(key==EVENT_UART) {
                if(flags&(EPOLLERR|EPOLLHUP)){bus_fault(s,FAULT_UART_RX);break;}
                if(flags&EPOLLIN) read_uart(s,mono_ns());
                if(s->healthy && (flags&EPOLLOUT)) tx_progress(s,mono_ns());
            } else if ((key & 0xff) == EVENT_CLIENT) {
                unsigned slot=(unsigned)((key>>8)&0xff);
                if (slot>=MAX_CLIENTS || s->clients[slot].fd<0 ||
                    (key>>16)!=s->clients[slot].generation) continue;
                if(flags&(EPOLLRDHUP|EPOLLERR|EPOLLHUP)) drop_client(s,slot);
                else {
                    if(flags&EPOLLOUT) flush_output(s,slot);
                    if(s->clients[slot].fd>=0 && (flags&EPOLLIN)) client_packet(s,slot);
                }
            }
        }
    }
    if(stopping && s->strict_temt && s->healthy) {
        if(s->lease.state!=WIRE_IDLE || !uart_closed(s))
            bus_fault(s,FAULT_UNCLOSED_WIRE);
    }
    if(stopping && s->klipper_owner>=0)
        bus_fault(s,FAULT_OWNER_LOST);
    if(!s->healthy) {
        send_fault_event(s);
        trace_lease_detail(s,false);
    }
    trace(s->healthy?"stopped":"transport_fault",s);
    return s->healthy?0:1;
}

void bus_close(struct bus *s)
{
    watchdog_close(&s->watchdog);
    for(unsigned i=0;i<MAX_CLIENTS;i++) drop_client(s,i);
    if(s->uart>=0) close(s->uart);
    if(s->listener>=0) {
        struct stat endpoint;
        if(s->socket_path[0] && lstat(s->socket_path,&endpoint)==0 &&
           S_ISSOCK(endpoint.st_mode) && endpoint.st_dev==s->socket_device &&
           endpoint.st_ino==s->socket_inode)
            (void)unlink(s->socket_path);
        close(s->listener);
    }
    if(s->timer>=0) close(s->timer);
    if(s->ep>=0) close(s->ep);
    journal_close(&s->journal);
    if(s->device_lock>=0) close(s->device_lock);
}
