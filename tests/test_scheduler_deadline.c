// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "internal.h"
#include <assert.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/timerfd.h>
#include <unistd.h>

/* Delayed reactor dispatch with real kernel socket readiness. A
 * previously held lease may close before a newly enqueued critical
 * request, but not after a critical waiting before the actual quiet
 * boundary, nor after scope revocation coincident with quiet. */
static void arbitration(bool critical_before_quiet,bool revoked,bool ineligible)
{
    int wire[2],ipc[2];
    assert(socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK,0,wire)==0);
    assert(socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK,0,ipc)==0);
    int timer=timerfd_create(CLOCK_MONOTONIC,TFD_NONBLOCK);
    int ep=epoll_create1(EPOLL_CLOEXEC);
    assert(timer>=0&&ep>=0);
    assert(watch(&(struct bus){.ep=ep},wire[0],EPOLLIN,EVENT_UART,EPOLL_CTL_ADD));
    assert(watch(&(struct bus){.ep=ep},ipc[0],EPOLLIN,client_key(0,1),EPOLL_CTL_ADD));
    uint64_t now=mono_ns();
    struct k2_context ctx={.client_generation=1,.revision=1,
        .flags=CTX_STRAP_RESTORED|CTX_MOTOR_TERMINAL,.motor_generation=1,
        .cfs_generation=1,.operation_epoch=1,.path_epoch=1,.identity_epoch=1};
    struct bus s={.healthy=true,.protocol_mode=true,.synthetic_pty=true,
        .klipper_owner=0,.inventory_owner=-1,.uart=wire[0],.ep=ep,.timer=timer,
        .quiet_ns=8*NS_MS,.last_activity=now-10*NS_MS,.cfs_verified_mask=1,
        .lease={.state=WIRE_CLOSING,.generic=true,.got_reply=true,
            .reply_within_deadline=true,.post_reply_unrelated=true,
            .held_for_unrelated=!ineligible,.post_reply_unknown=ineligible,
            .owner=0,.generation=1,.id=7,.deadline=now+100*NS_MS,
            .close_deadline=now-20*NS_MS,.tx_start=now-80*NS_MS,
            .admitted_context=ctx,.outcome=PROBE_OK,
            .op={.address=1,.response_ms=500}}};
    for(unsigned i=0;i<MAX_CLIENTS;i++)s.clients[i].fd=-1;
    s.clients[0]=(struct client){.fd=ipc[0],.klipper=true,.generation=1,.context=ctx};
    struct k2_request sample={.revision=1,.response_ms=500,.attempts=1};
    assert(k2_build_frame(1,0xff,0x0a,NULL,0,&sample.frame));
    assert(k2_work_describe(&sample,&s.lease.work));
    assert(recovery_policy_load(getenv("K2_BUS_POLICY"),&s.recovery));
    uint8_t data[6]={25,34,0,0,0,0};
    assert(k2_build_frame(1,0,0x0a,data,sizeof(data),&s.lease.response));
    struct k2_request urgent={.revision=1,.response_ms=1000,.attempts=1};
    uint8_t query=11;
    assert(k2_build_frame(0x83,0,0x0c,&query,1,&urgent.frame));
    struct pending_work *p=&s.clients[0].pending[0];
    *p=(struct pending_work){.used=true,.id=8,.sequence=1,.context=ctx,
        .expiry_ns=now+LAB_CRITICAL_LIMIT_NS,
        .enqueued_ns=now-(critical_before_quiet?3:1)*NS_MS};
    assert(k2_work_describe(&urgent,&p->work));
    if(revoked)s.clients[0].context.identity_epoch=2;
    tick(&s,now);
    if(critical_before_quiet || revoked || ineligible) {
        assert(!s.healthy);
        assert(s.fault_reason==(revoked?FAULT_CONTROL:FAULT_UNCLOSED_WIRE));
        assert(s.tx_count==0);
        assert(s.lease.diagnostics.reasons==(revoked?
            DETAIL_SCOPE|DETAIL_AUTHORITY:DETAIL_CLOSURE));
    } else {
        assert(s.healthy && s.lease.id==8 && s.tx_count==1);
        uint8_t packet[IPC_MAX],tx[K2_FRAME_MAX];
        ssize_t n=recv(ipc[1],packet,sizeof(packet),0);
        struct ipc_packet result;
        assert(n>0&&ipc_decode(packet,(size_t)n,&result));
        assert(result.id==7&&result.result==IPC_OK);
        n=read(wire[1],tx,sizeof(tx));
        assert(n==(ssize_t)urgent.frame.len&&!memcmp(tx,urgent.frame.bytes,(size_t)n));
    }
    close(ep);close(timer);close(wire[0]);close(wire[1]);close(ipc[0]);close(ipc[1]);
}

/* Clean and CRC-bad+good responses delivered after original response
 * deadline cannot be accepted merely because tick has not yet fired. */
static void late_read(bool corrupt_first)
{
    int wire[2];
    assert(socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK,0,wire)==0);
    uint64_t now=mono_ns();
    struct bus s={.healthy=true,.uart=wire[0],
        .lease={.state=WIRE_RX,.generic=true,.deadline=now-1,
                .op={.address=1,.response_ms=100}}};
    struct k2_request r={.revision=1,.response_ms=100,.attempts=1};
    assert(k2_build_frame(1,0xff,0x0a,NULL,0,&r.frame));
    assert(k2_work_describe(&r,&s.lease.work));
    struct k2_frame reply;
    uint8_t data[6]={25,34,0,0,0,0};
    assert(k2_build_frame(1,0,0x0a,data,sizeof(data),&reply));
    if(corrupt_first) {
        reply.bytes[reply.len-1]^=1;
        assert(write(wire[1],reply.bytes,reply.len)==(ssize_t)reply.len);
        reply.bytes[reply.len-1]^=1;
    }
    assert(write(wire[1],reply.bytes,reply.len)==(ssize_t)reply.len);
    read_uart(&s,now);
    assert(s.lease.malformed && !s.lease.got_reply && s.lease.outcome==PROBE_INVALID);
    assert(s.lease.diagnostics.counts[OBS_LATE]==1);
    assert(s.lease.diagnostics.counts[OBS_CRC]==(unsigned)corrupt_first);
    assert(s.lease.diagnostics.first_rx==now && !s.lease.diagnostics.first_match);
    close(wire[0]);close(wire[1]);
}

static void late_complete_trailing_crc(void)
{
    int wire[2];assert(socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK,0,wire)==0);
    uint64_t now=mono_ns();
    struct bus s={.healthy=true,.uart=wire[0],.lease={.state=WIRE_CLOSING,
        .generic=true,.got_reply=true,.reply_within_deadline=true,.deadline=now-1,
        .tx_verified=true,.outcome=PROBE_OK}};
    assert(recovery_policy_load(getenv("K2_BUS_POLICY"),&s.recovery));
    struct k2_request r={.revision=1,.response_ms=1000,.attempts=1,.flags=REQ_PERIODIC};
    uint8_t query=11,data[8]={0};
    assert(k2_build_frame(0x84,0,0x0c,&query,1,&r.frame));
    assert(k2_work_describe(&r,&s.lease.work));
    assert(k2_build_frame(0x84,0,0x0c,data,sizeof(data),&s.lease.response));
    struct k2_frame bad=s.lease.response;bad.bytes[bad.len-1]^=1;
    assert(write(wire[1],bad.bytes,bad.len)==(ssize_t)bad.len);
    read_uart(&s,now);
    assert(s.lease.malformed && !s.lease.post_reply_crc_noise && s.lease.outcome==PROBE_INVALID);
    close(wire[0]);close(wire[1]);
}

static void late_mutation(bool motor)
{
    int wire[2],ipc[2];
    assert(socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK,0,wire)==0);
    assert(socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK,0,ipc)==0);
    int ep=epoll_create1(EPOLL_CLOEXEC),timer=timerfd_create(CLOCK_MONOTONIC,TFD_NONBLOCK);
    assert(ep>=0&&timer>=0);
    assert(watch(&(struct bus){.ep=ep},ipc[0],EPOLLIN,client_key(0,1),EPOLL_CTL_ADD));
    uint64_t now=mono_ns();
    struct k2_context ctx={.client_generation=1,.revision=1,
        .flags=CTX_STRAP_RESTORED|CTX_MOTOR_TERMINAL|CTX_CFS_PATH,
        .motor_generation=1,.cfs_generation=1,.operation_epoch=1,
        .path_epoch=1,.identity_epoch=1};
    struct bus s={.healthy=true,.protocol_mode=true,.uart=wire[0],.ep=ep,.timer=timer,
        .klipper_owner=0,.inventory_owner=-1,.quiet_ns=8*NS_MS,
        .lease={.state=WIRE_RX,.generic=true,.deadline=now-1,
                .owner=0,.generation=1,.id=9,.admitted_context=ctx,
                .tx_verified=true,.tx_start=now-100*NS_MS,
                .op={.address=motor?0x81:1,.response_ms=100}}};
    for(unsigned i=0;i<MAX_CLIENTS;i++)s.clients[i].fd=-1;
    s.clients[0]=(struct client){.fd=ipc[0],.klipper=true,.generation=1,.context=ctx};
    struct k2_request r={.revision=1,.response_ms=100,.attempts=1};
    struct k2_frame answer;
    if(motor) {
        uint8_t opcode=2;
        assert(k2_build_frame(0x81,0,0x11,&opcode,1,&r.frame));
        assert(k2_build_frame(0x81,0,0x11,&opcode,1,&answer));
    } else {
        uint8_t command[3]={1,4,0};
        assert(k2_build_frame(1,0xff,0x10,command,sizeof(command),&r.frame));
        assert(k2_build_frame(1,0,0x10,NULL,0,&answer));
    }
    assert(k2_work_describe(&r,&s.lease.work));
    assert(s.lease.work.mutation && s.lease.work.response==RESPONSE_SINGLE);
    assert(k2_work_match(&s.lease.work,&answer)==CFS_REPLY_MATCHED);
    assert(write(wire[1],answer.bytes,answer.len)==(ssize_t)answer.len);
    read_uart(&s,now);
    assert(s.lease.malformed && !s.lease.got_reply && s.lease.outcome==PROBE_INVALID);
    tick(&s,now);
    assert(s.lease.state==WIRE_CLOSING);
    // Socketpair confirms no backlog and actual quiet; no new TX.
    uint64_t closed=s.last_activity+s.quiet_ns;
    tick(&s,closed);
    assert(s.quarantine_count==1 && s.quarantine[0].function==JOURNAL_WILDCARD_FUNCTION);
    assert(s.tx_count==0);
    if(motor) {
        uint8_t packet[IPC_MAX];struct ipc_packet result;
        ssize_t n=recv(ipc[1],packet,sizeof(packet),0);
        assert(s.healthy && n>0 && ipc_decode(packet,(size_t)n,&result));
        assert(result.id==9 && result.result==IPC_AMBIGUOUS);
    } else {
        assert(!s.healthy && s.fault_reason==FAULT_CFS_MOTION_UNCERTAIN);
    }
    close(ep);close(timer);close(wire[0]);close(wire[1]);close(ipc[0]);close(ipc[1]);
}

static void trailing_event_during_owned_hold(bool motor)
{
    int wire[2];
    assert(socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK,0,wire)==0);
    uint64_t now=mono_ns();
    struct bus s={.healthy=true,.uart=wire[0],
        .lease={.state=WIRE_CLOSING,.generic=true,.got_reply=true,
            .reply_within_deadline=true,.post_reply_unrelated=true,
            .held_for_unrelated=true,.deadline=now+100*NS_MS,
            .close_deadline=now-NS_MS,.outcome=PROBE_OK}};
    struct k2_request sample={.revision=1,.response_ms=500,.attempts=1};
    assert(k2_build_frame(1,0xff,0x0a,NULL,0,&sample.frame));
    assert(k2_work_describe(&sample,&s.lease.work));
    assert(recovery_policy_load(getenv("K2_BUS_POLICY"),&s.recovery));
    uint8_t data[6]={25,34,0,0,0,0};
    assert(k2_build_frame(1,0,0x0a,data,sizeof(data),&s.lease.response));
    struct k2_frame event;
    uint8_t fault[8]={1,0,0,0,0,0,0,0};
    uint8_t slots[4]={0};
    assert(motor?k2_build_frame(0x83,2,0x0c,fault,sizeof(fault),&event):
                 k2_build_frame(2,0x30,0x0a,slots,sizeof(slots),&event));
    assert(write(wire[1],event.bytes,event.len)==(ssize_t)event.len);
    read_uart(&s,now);
    assert(!s.healthy && s.fault_reason==FAULT_UNVERIFIED_TRAILING_EVENT && s.tx_count==0);
    assert(s.lease.diagnostics.counts[OBS_FOREIGN_EVENT]==1);
    assert(s.lease.diagnostics.counts[OBS_UNMATCHED]==1);
    assert(s.lease.diagnostics.reasons==DETAIL_FOREIGN_RECOVERY_BLOCKED);
    close(wire[0]);close(wire[1]);
}

/* Actual reactor read + bounded nonblocking diagnostic publication. */
static void failure_observations(void)
{
    int wire[2],sink[2];
    assert(socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK,0,wire)==0);
    assert(pipe2(sink,O_NONBLOCK|O_CLOEXEC)==0);
    struct bus_logger log={.running=true,.writer=sink[1]};
    uint64_t now=mono_ns();
    struct bus s={.healthy=true,.uart=wire[0],.logger=&log,.epoch=23,
        .lease={.state=WIRE_DRAIN,.generic=true,.deadline=now+100*NS_MS,
            .tx_start=now-NS_MS,.id=7,.generation=3,.op={.address=1,.response_ms=100}}};
    struct k2_request req={.revision=1,.response_ms=100,.attempts=1};
    assert(k2_build_frame(1,0xff,0x0a,NULL,0,&req.frame));
    assert(k2_work_describe(&req,&s.lease.work));
    s.lease.tx=req.frame;
    uint8_t data[6]={25,34,0,0,0,0};
    struct k2_frame good,bad,foreign,conflict;
    assert(k2_build_frame(1,0,0x0a,data,sizeof(data),&good));
    assert(k2_build_frame(2,0,0x0a,data,sizeof(data),&foreign));
    data[0]=26;
    assert(k2_build_frame(1,0,0x0a,data,sizeof(data),&conflict));
    bad=good;bad.bytes[bad.len-1]^=1;
    const uint8_t noise[]={0x22,0xf7,1,0};
    assert(write(wire[1],noise,sizeof(noise))==(ssize_t)sizeof(noise));
    assert(write(wire[1],bad.bytes,bad.len)==(ssize_t)bad.len);
    assert(write(wire[1],good.bytes,good.len)==(ssize_t)good.len);
    assert(write(wire[1],good.bytes,good.len)==(ssize_t)good.len);
    assert(write(wire[1],conflict.bytes,conflict.len)==(ssize_t)conflict.len);
    assert(write(wire[1],foreign.bytes,foreign.len)==(ssize_t)foreign.len);
    read_uart(&s,now);
    struct lease_diagnostics *d=&s.lease.diagnostics;
    assert(d->counts[OBS_CRC]==1 && d->counts[OBS_FRAMING]==1 && d->counts[OBS_NOISE]==1);
    assert(d->counts[OBS_DUPLICATE]==1 && d->counts[OBS_UNMATCHED]==1);
    assert(d->counts[OBS_CONFLICT]==1 && d->counts[OBS_REJECTED]==1);
    assert(d->counts[OBS_FOREIGN_EVENT]==0 && d->reasons==0);
    assert(d->first_rx==now && d->last_rx==now && d->first_match==now);
    assert(s.lease.malformed && s.lease.got_reply);
    for(unsigned i=0;i<UINT16_MAX+2u;i++) observe_lease(&s.lease,OBS_NOISE);
    assert(d->counts[OBS_NOISE]==UINT16_MAX && d->overflow==(1u<<OBS_NOISE));
    trace_lease_detail(&s,true);
    trace_lease_detail(&s,true);  // one detail per lease, even on repeated calls
    char out[1024]={0};
    ssize_t n=read(sink[0],out,sizeof(out)-1);
    assert(n>0 && n<640);
    assert(strstr(out,"event=lease_detail epoch=23 gen=3 job=7 task=0"));
    assert(strstr(out,"tx_closed_us=-1"));
    assert(strstr(out,"crc=1 framing=1 noise=65535 partial_expired=0 unmatched=1 duplicate=1"));
    assert(strstr(out,"rejected=1 conflict=1 foreign_event=0 overflow=4"));
    assert(read(sink[0],out,sizeof(out))<0 && errno==EAGAIN);
    // Every counter and identifier has its maximum representable
    // formatted width; even this record fits the existing logger limit.
    struct lease real=s.lease;
    uint64_t epoch=s.epoch;
    s.epoch=UINT64_MAX;
    s.lease.id=s.lease.generation=s.lease.lifecycle_id=UINT64_MAX;
    s.lease.tx_start=1;
    s.lease.rx_start=d->first_rx=d->last_rx=d->first_match=UINT64_MAX;
    for(unsigned j=0;j<OBS_COUNT;j++) d->counts[j]=UINT16_MAX;
    d->overflow=UINT16_MAX;d->reasons=UINT32_MAX;d->emitted=false;
    trace_lease_detail(&s,true);
    memset(out,0,sizeof(out));
    n=read(sink[0],out,sizeof(out)-1);
    assert(n>0 && n<640 && strstr(out,"overflow=ffff"));
    s.lease=real;s.epoch=epoch;
    // The trace for a queued work must not claim ownership of the active
    // lifecycle operation. This is sampled independently of wire status.
    s.lease.op.op=K2_A2;s.lease.lifecycle=true;
    trace_request("pre_tx_deferred",&s,99,&s.lease.work,IPC_DEFERRED,1);
    memset(out,0,sizeof(out));
    n=read(sink[0],out,sizeof(out)-1);
    assert(n>0 && strstr(out,"job=99 op=0 address=1") && strstr(out,"lifecycle=0"));
    // New cause/class gets its first receipt even when aggregate count is
    // not a power of two; critical deadline is never sampled away.
    s.diagnostic_trace=false;
    trace_refusal(&s,0,101,&s.lease.work,IPC_BUSY,REFUSAL_IDLE_WIRE_BUSY,0);
    trace_refusal(&s,0,102,&s.lease.work,IPC_BUSY,REFUSAL_IDLE_WIRE_BUSY,0);
    trace_refusal(&s,0,103,&s.lease.work,IPC_INVALID,REFUSAL_SCOPE_OR_AUTHORITY,0);
    memset(out,0,sizeof(out));
    char refusals[2048]={0};
    n=read(sink[0],refusals,sizeof(refusals)-1);
    assert(n>0 && strstr(refusals,"job=103") && strstr(refusals,"cause=scope_or_authority critical=0 cause_count=1 count=3"));
    s.lease.work.critical=true;
    trace_refusal(&s,0,104,&s.lease.work,IPC_BUSY,REFUSAL_IDLE_WIRE_BUSY,0);
    for(unsigned j=0;j<3;j++)
        trace_refusal(&s,0,105+j,&s.lease.work,IPC_FAULT,REFUSAL_CRITICAL_QUEUE_DEADLINE,0);
    memset(refusals,0,sizeof(refusals));
    n=read(sink[0],refusals,sizeof(refusals)-1);
    assert(n>0 && strstr(refusals,"job=104") && strstr(refusals,"cause=idle_wire_busy critical=1 cause_count=1"));
    assert(strstr(refusals,"job=107") && strstr(refusals,"cause=critical_queue_deadline critical=1 cause_count=3"));
    // Full-width cumulative data retains terminal fields via fallback.
    s.tx_count=s.rx_count=s.invalid_count=s.unmatched_count=UINT64_MAX;
    s.event_conflicts=s.request_refusals=s.max_critical_queue_ns=s.max_ordinary_queue_ns=UINT64_MAX;
    s.epoch=s.lease.id=s.lease.deadline=UINT64_MAX;
    trace("transport_fault",&s);
    assert(atomic_load(&log.terminal_ready) && log.terminal_size<640);
    assert(strstr(log.terminal,"event_conflicts=18446744073709551615"));
    assert(strstr(log.terminal,"request_refusals=18446744073709551615"));
    s.diagnostic_trace=true;
    // Maximum-width refusal and conflict records remain atomic, with
    // explicit timestamps and no silent format loss.
    s.clients[0].generation=UINT64_MAX;
    s.clients[0].context.revision=s.clients[0].context.motor_generation=
        s.clients[0].context.cfs_generation=UINT64_MAX;
    s.lease.generation=s.lease.work.request.token=UINT64_MAX;
    s.lease.work.request.frame.bytes[1]=0x84;
    struct pending_work widest={.id=UINT64_MAX,.work=s.lease.work};
    trace_event_conflict(&s,&s.clients[0],&widest,UINT64_MAX);
    memset(out,0,sizeof(out));n=read(sink[0],out,sizeof(out)-1);
    assert(n>0 && n<640 && strstr(out,"mono_ns=18446744073709551615"));
    assert(strstr(out,"blocker_gen=18446744073709551615"));
    trace_refusal(&s,0,UINT64_MAX,&widest.work,IPC_FAULT,REFUSAL_CRITICAL_QUEUE_DEADLINE,UINT64_MAX);
    memset(out,0,sizeof(out));n=read(sink[0],out,sizeof(out)-1);
    assert(n>0 && n<640 && strstr(out,"mono_ns=18446744073709551615"));
    assert(strstr(out,"active_deadline_ns=18446744073709551615"));
    bus_logger_write(&log,out,641);
    assert(atomic_load(&log.format_dropped)==1 && atomic_load(&log.dropped)==1);
    // Saturated logger pipe: the exact same bounded summary attempt must
    // return without a reader, increment drop telemetry and leave bus state.
    memset(out,'x',sizeof(out));
    while(write(sink[1],out,sizeof(out))==(ssize_t)sizeof(out)) {}
    assert(errno==EAGAIN);
    d->emitted=false;
    trace_lease_detail(&s,true);
    assert(atomic_load(&log.dropped)==2 && s.healthy);
    close(sink[0]);close(sink[1]);close(wire[0]);close(wire[1]);
}

/* A terminal reply already readable in the same reactor dispatch is
 * processed before an event decision; the ordinary closure guard is not
 * the extended unresolved operation. A genuinely unresolved lease gives
 * the exact no-TX result. */
static void event_conflict_rx_boundary(unsigned scenario)
{
    int wire[2],ipc[2];
    assert(socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK,0,wire)==0);
    assert(socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK,0,ipc)==0);
    int ep=epoll_create1(EPOLL_CLOEXEC),timer=timerfd_create(CLOCK_MONOTONIC,TFD_NONBLOCK);
    assert(ep>=0 && timer>=0);
    uint64_t now=mono_ns();
    struct k2_context ctx={.client_generation=1,.revision=1,
        .flags=CTX_STRAP_RESTORED|CTX_MOTOR_TERMINAL|CTX_CFS_PATH,
        .motor_generation=1,.cfs_generation=1,.operation_epoch=1,.path_epoch=1,.identity_epoch=1};
    struct bus s={.healthy=true,.protocol_mode=true,.synthetic_pty=true,
        .klipper_owner=0,.uart=wire[0],.ep=ep,.timer=timer,.quiet_ns=8*NS_MS,
        .last_activity=now,.cfs_verified_mask=1,
        .lease={.state=WIRE_RX,.generic=true,.owner=0,.generation=1,.id=7,
            .deadline=now+45000*NS_MS,.tx_start=now-NS_MS,.tx_verified=true,
            .admitted_context=ctx,.op={.address=1,.response_ms=45000}}};
    for(unsigned i=0;i<MAX_CLIENTS;i++) s.clients[i].fd=-1;
    s.clients[0]=(struct client){.fd=ipc[0],.klipper=true,.generation=1,.context=ctx};
    struct k2_request path={.revision=1,.response_ms=45000,.attempts=1};
    uint8_t unload[2]={1,1};
    assert(k2_build_frame(1,0xff,0x11,unload,sizeof(unload),&path.frame));
    assert(k2_work_describe(&path,&s.lease.work) && s.lease.work.blocks_event_verification);
    s.lease.tx=path.frame;s.lease.written=path.frame.len;
    struct pending_work *pending=&s.clients[0].pending[0];
    *pending=(struct pending_work){.used=true,.id=8,.sequence=1,.context=ctx,
        .enqueued_ns=now,.expiry_ns=now+LAB_CRITICAL_LIMIT_NS};
    struct k2_request event={.revision=1,.response_ms=250,.attempts=1,.flags=REQ_EVENT_VERIFY};
    uint8_t query=11;
    assert(k2_build_frame(0x81,0,0x0c,&query,1,&event.frame));
    assert(k2_work_describe(&event,&pending->work));
    struct k2_frame reply,unrelated;
    assert(k2_build_frame(1,0,0x11,NULL,0,&reply));
    assert(k2_build_frame(2,0,0x0a,NULL,0,&unrelated));
    // 0 unresolved; 1 terminal ready; 2 terminal behind >512 queued
    // bytes; 3 continuous-ready backlog modeled by >512 unrelated bytes;
    // 4 terminal within first batch followed by backlog; 5 revoked epoch.
    if(scenario==1 || scenario==4)
        assert(write(wire[1],reply.bytes,reply.len)==(ssize_t)reply.len);
    if(scenario>=2 && scenario<=4)
        for(unsigned j=0;j<100;j++)
            assert(write(wire[1],unrelated.bytes,unrelated.len)==(ssize_t)unrelated.len);
    if(scenario==2)
        assert(write(wire[1],reply.bytes,reply.len)==(ssize_t)reply.len);
    if(scenario==5) {
        s.clients[0].context.revision++;
        s.clients[0].context.motor_generation++;
    }
    if(scenario==6) {
        s.clients[0].context.revision++;
        s.clients[0].context.flags|=CTX_HOMING;
    }
    if(scenario==7) {
        s.quarantine[0]=(struct wire_key){.address=0x81,.function=0x0c};
        s.quarantine_count=1;
    }
    tick(&s,now);
    uint8_t packet[IPC_MAX];struct ipc_packet result;
    ssize_t n=recv(ipc[1],packet,sizeof(packet),0);
    assert(s.healthy && s.tx_count==0 && s.lease.id==7);
    if(scenario==1 || scenario==4) {
        assert(s.lease.state==WIRE_CLOSING && s.lease.got_reply && pending->used);
        assert(n<0 && errno==EAGAIN);
    } else {
        assert(s.lease.state==WIRE_RX && !s.lease.got_reply && !pending->used);
        assert(n>0 && ipc_decode(packet,(size_t)n,&result));
        unsigned expected=scenario==7?IPC_READ_FENCED:scenario>=5?IPC_INVALID:IPC_LEASE_CONFLICT;
        assert(result.id==8 && result.result==expected && !result.size);
    }
    if(scenario>=2 && scenario<=4) {
        int remaining=0;
        assert(ioctl(wire[0],FIONREAD,&remaining)==0 && remaining>0);
    }
    close(ep);close(timer);close(wire[0]);close(wire[1]);close(ipc[0]);close(ipc[1]);
}

int main(void)
{
    struct bus s={.healthy=true,.klipper_owner=-1,.session_token=1,
                  .session_deadline=100};
    for(unsigned i=0;i<MAX_CLIENTS;i++) s.clients[i].fd=-1;
    tick(&s,100);
    assert(!s.healthy && s.fault_reason==FAULT_CRITICAL_DEADLINE);
    assert(s.tx_count==0);

    s=(struct bus){.healthy=true,.klipper_owner=-1};
    for(unsigned i=0;i<MAX_CLIENTS;i++) s.clients[i].fd=-1;
    s.clients[0].fd=0;
    s.clients[0].pending[0]=(struct pending_work){.used=true,.expiry_ns=100};
    s.clients[0].pending[0].work.critical=true;
    tick(&s,100);
    assert(!s.healthy && s.fault_reason==FAULT_CRITICAL_DEADLINE);
    assert(s.tx_count==0);
    int wire[2];
    assert(socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK,0,wire)==0);
    int timer=timerfd_create(CLOCK_MONOTONIC,TFD_NONBLOCK);
    assert(timer>=0);
    uint64_t now=mono_ns();
    s=(struct bus){.healthy=true,.klipper_owner=-1,.inventory_owner=-1,
        .uart=wire[0],.timer=timer,.quiet_ns=8*NS_MS,
        .last_activity=now-60*NS_MS,
        .lease={.state=WIRE_CLOSING,.close_deadline=now-NS_MS,
                .outcome=PROBE_OK,.tx_start=now-65*NS_MS,
                .op={.op=K2_A2,.address=1}}};
    for(unsigned i=0;i<MAX_CLIENTS;i++) s.clients[i].fd=-1;
    tick(&s,now);
    assert(s.healthy && s.lease.state==WIRE_IDLE);

    // Same overdue dispatch, but a partial frame is still owned. It
    // must fail rather than declare quiet on scheduling delay alone.
    s.lease.state=WIRE_CLOSING;
    s.lease.close_deadline=now-NS_MS;
    s.parser.partial.len=1;
    s.parser.started=now;
    tick(&s,now);
    assert(!s.healthy && s.fault_reason==FAULT_UNCLOSED_WIRE);
    assert(s.lease.diagnostics.reasons&DETAIL_CLOSURE);
    close(timer);close(wire[0]);close(wire[1]);
    failure_observations();
    for(unsigned i=0;i<8;i++) event_conflict_rx_boundary(i);
    arbitration(false,false,false);
    arbitration(true,false,false);
    arbitration(false,true,false);
    arbitration(false,false,true);
    late_read(false);
    late_read(true);
    late_complete_trailing_crc();
    late_mutation(false);
    late_mutation(true);
    trailing_event_during_owned_hold(false);
    trailing_event_during_owned_hold(true);
    puts("scheduler deadline and actual closure predicate tests passed");
    return 0;
}
