# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
#
# This file may be distributed under the terms of the GNU General Public
# License version 3 or later.
#
# Part of K2 Unlocked Hardware Bus.
# Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

"""Host-only actual daemon syscall faults against an isolated PTY.

K2_BUS_BIN and K2_UART_FAULT_SHIM name the native local executable and test
shim. Do not run against any physical device.
"""
import os
import pty
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time
import tty

from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from client.native_test_abi import build_485_body, build_485_frame
from client.native_test_abi import (
    HEADER, HELLO, HELLO_SNAPSHOT, SET_CONTEXT, CONTEXT, REQUEST, TRANSACTION,
    COMPLETE, FAULT_EVENT, FAULT_EVENT_DATA, FAULT, OK, _encode, _decode,
)


def run(mode):
    binary = os.environ["K2_BUS_BIN"]
    shim = os.environ["K2_UART_FAULT_SHIM"]
    with tempfile.TemporaryDirectory(prefix="k2-uart-inject-") as tmp:
        endpoint = os.path.join(tmp, "bus.sock")
        master, slave = pty.openpty()
        tty.setraw(slave)
        tty_path = os.ttyname(slave)
        assert tty_path.startswith("/dev/pts/")
        env = dict(os.environ, LD_PRELOAD=shim, K2_TEST_FAULT_TTY=tty_path,
                   K2_TEST_FAULT_MODE=mode)
        process = subprocess.Popen([binary, "--emulator-protocol", tty_path,
                                    endpoint, "--emulator-model", "plus", "--host-pty-test"],
                                   env=env, stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL)
        client = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        client.settimeout(2.)
        try:
            until = time.monotonic()+2.
            while not os.path.exists(endpoint):
                assert time.monotonic()<until and process.poll() is None
                time.sleep(.002)
            client.connect(endpoint)
            def req(kind, ident, payload):
                client.sendall(_encode(kind,ident,payload))
                packet = _decode(client.recv(2048))
                assert packet[:3] == (COMPLETE,ident,OK),packet
                return packet[3]
            epoch, generation, _, _, _, _, _ = HELLO_SNAPSHOT.unpack(req(HELLO,1,b"K"))
            req(SET_CONTEXT,2,CONTEXT.pack(generation,1,0,1,1,1,1,1))
            body=build_485_body(1,0xa2)
            full=build_485_frame(1,0xa2)
            started=time.monotonic()
            client.sendall(_encode(REQUEST,3,
                           TRANSACTION.pack(0,1,10,1,0,0,0,bytes(12),0)+body))
            wire=b""
            until=time.monotonic()+.2
            while len(wire)<len(full) and time.monotonic()<until:
                r,_,_=select.select([master],[],[],.01)
                if r: wire+=os.read(master,512)
                if process.poll() is not None: break
            if mode=="partial_error":
                assert 0<len(wire)<len(full),wire
            else:
                assert wire==full,wire
                reply=build_485_frame(1,0xa2,bytes([1,0,1])+bytes(11))
                if mode == "stop_drain":
                    process.terminate()
                else:
                    os.write(master,reply)
            kind, ident, status, payload = _decode(client.recv(2048))
            elapsed=time.monotonic()-started
            if mode in ("stuck_temt","partial_error","stop_drain","rx_eio","rx_eof"):
                assert kind==FAULT_EVENT and status==FAULT
                event_epoch,event_generation,request,_,reason=FAULT_EVENT_DATA.unpack(payload)
                assert (event_epoch,event_generation,request)==(epoch,generation,3)
                expected_reason={"stuck_temt":3,"partial_error":2,"stop_drain":6,"rx_eio":1,"rx_eof":1}
                assert reason==expected_reason[mode], reason
                assert elapsed<.3,elapsed
                # No replay of a partial/uncertain write.
                assert not select.select([master],[],[],.02)[0]
            else:
                assert (kind,ident,status,payload)==(COMPLETE,3,OK,reply)
                if mode=="delayed_temt":
                    assert elapsed>=.020,elapsed
            print(mode, "passed", "elapsed_ms", round(elapsed*1000,2))
        finally:
            client.close()
            process.terminate()
            process.wait(timeout=3)
            os.close(master); os.close(slave)


def test_partial_lifecycle_generation():
    binary=os.environ["K2_BUS_BIN"]
    shim=os.environ["K2_UART_FAULT_SHIM"]
    with tempfile.TemporaryDirectory(prefix="k2-generation-inject-") as tmp:
        endpoint=os.path.join(tmp,"bus.sock")
        master,slave=pty.openpty();tty.setraw(slave)
        tty_path=os.ttyname(slave)
        env=dict(os.environ,LD_PRELOAD=shim,K2_TEST_FAULT_TTY=tty_path,
                 K2_TEST_FAULT_MODE="partial_generation")
        process=subprocess.Popen([binary,"--emulator-protocol",tty_path,endpoint,
                                  "--emulator-model","plus","--host-pty-test"],
                                 env=env,stderr=subprocess.DEVNULL)
        client=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET)
        client.settimeout(2)
        try:
            until=time.monotonic()+2
            while not os.path.exists(endpoint):
                assert time.monotonic()<until and process.poll() is None
                time.sleep(.002)
            client.connect(endpoint)
            client.sendall(_encode(HELLO,1,b"K"))
            epoch,gen,*_=HELLO_SNAPSHOT.unpack(_decode(client.recv(2048))[3])
            flags=(1<<0)|(1<<6)
            client.sendall(_encode(SET_CONTEXT,2,CONTEXT.pack(gen,1,flags,1,1,1,1,1)))
            assert _decode(client.recv(2048))[:3]==(COMPLETE,2,OK)
            # CFS_INIT starts actual addressed probe in generation one.
            client.sendall(_encode(11,3,struct.pack("<QBBB",1,1,1,0)+bytes(52)))
            assert _decode(client.recv(2048))[0]==129
            assert select.select([master],[],[],1)[0]
            partial=os.read(master,512)
            assert 0<len(partial)<len(build_485_frame(1,0xa2)),partial
            client.sendall(_encode(SET_CONTEXT,4,CONTEXT.pack(gen,2,flags,1,2,1,1,2)))
            got=[]
            for _ in range(3):
                p=_decode(client.recv(2048));got.append(p)
                if p[0]==FAULT_EVENT:break
            fault=got[-1]
            assert fault[0]==FAULT_EVENT and fault[2]==FAULT,fault
            assert FAULT_EVENT_DATA.unpack(fault[3])==(epoch,gen,3,0,5)
            assert not select.select([master],[],[],.25)[0]
            print("partial lifecycle generation revoke passed")
        finally:
            client.close();process.terminate();process.wait(timeout=2)
            os.close(master);os.close(slave)


def test_actual_closing_corruption(kind):
    binary=os.environ["K2_BUS_BIN"];shim=os.environ["K2_UART_FAULT_SHIM"]
    with tempfile.TemporaryDirectory(prefix="k2-closure-inject-") as tmp:
        endpoint=os.path.join(tmp,"bus.sock")
        master,slave=pty.openpty();tty.setraw(slave)
        tty_path=os.ttyname(slave)
        env=dict(os.environ,LD_PRELOAD=shim,K2_TEST_FAULT_TTY=tty_path,
                 K2_TEST_FAULT_MODE="closure")
        process=subprocess.Popen([binary,"--emulator-protocol",tty_path,endpoint,
                                  "--emulator-model","plus","--host-pty-test"],
                                 env=env,stderr=subprocess.PIPE)
        client=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET)
        client.settimeout(2)
        pending=b""
        def event(name,job):
            nonlocal pending
            until=time.monotonic()+1
            while time.monotonic()<until:
                while b"\n" in pending:
                    line,pending=pending.split(b"\n",1)
                    if b"event="+name.encode()+b" " in line and b"job="+str(job).encode()+b" " in line:
                        return
                if select.select([process.stderr],[],[],.05)[0]:
                    pending+=os.read(process.stderr.fileno(),4096)
            raise AssertionError((name,job,pending,process.poll()))
        def wire(addr,fn,payload=b""):
            return build_485_frame(addr,fn,payload)
        def req(id,addr,fn,payload=b"",header=0,reply=None):
            body=build_485_body(addr,fn,payload,header_byte=header)
            client.sendall(_encode(REQUEST,id,TRANSACTION.pack(0,revision,500,1,0,0,0,bytes(12),0)+body))
            expected=build_485_frame(addr,fn,payload,header_byte=header)
            assert select.select([master],[],[],1)[0]
            raw=os.read(master,512)
            assert raw==expected,(raw,expected)
            event("tx_closed",id)
            if reply is not None: os.write(master,reply)
        try:
            until=time.monotonic()+2
            while not os.path.exists(endpoint):
                assert time.monotonic()<until and process.poll() is None
                time.sleep(.002)
            client.connect(endpoint)
            client.sendall(_encode(HELLO,1,b"K"))
            epoch,gen,*_=HELLO_SNAPSHOT.unpack(_decode(client.recv(2048))[3])
            revision=1
            flags=(1<<4)|(1<<6)
            client.sendall(_encode(SET_CONTEXT,2,CONTEXT.pack(gen,revision,flags,1,1,1,1,1)))
            assert _decode(client.recv(2048))[:3]==(COMPLETE,2,OK)
            req(3,0x81,0x0e,b"\x02",reply=wire(0x81,0x0e,b"\x81"))
            assert _decode(client.recv(2048))[:3]==(COMPLETE,3,OK)
            revision=2;flags=(1<<6)|(1<<7)|(1<<16)
            client.sendall(_encode(SET_CONTEXT,4,CONTEXT.pack(gen,revision,flags,1,1,1,1,1)))
            assert _decode(client.recv(2048))[:3]==(COMPLETE,4,OK)
            if kind=="motor_crc":
                valid=wire(0x81,0x0c,bytes(8))
                req(5,0x81,0x0c,b"\x0b",reply=valid)
            else:
                valid=wire(0x11,0x02,b"unknown")
                req(5,0x11,0x02,header=0xff,reply=valid)
            event("wire_closing",5)
            # This is a controlled fault injected after a driver-TEMT
            # and actual closing transition, never during TX drain.
            corrupt=(valid[:-1]+bytes([valid[-1]^1]) if kind=="motor_crc"
                     else valid[:4])
            os.write(master,corrupt)
            p=_decode(client.recv(2048))
            if kind=="motor_crc":
                assert p[:3]==(COMPLETE,5,4),p
            else:
                assert p[0]==FAULT_EVENT and p[2]==FAULT,p
                assert FAULT_EVENT_DATA.unpack(p[3])[-1]==4
            print("actual closing",kind,"passed")
        finally:
            client.close();process.terminate();process.wait(timeout=2)
            process.stderr.close();os.close(master);os.close(slave)


def test_slow_regular_stderr_not_reactor():
    binary=os.environ["K2_BUS_BIN"];shim=os.environ["K2_UART_FAULT_SHIM"]
    with tempfile.TemporaryDirectory(prefix="k2-logger-inject-") as tmp:
        endpoint=os.path.join(tmp,"bus.sock")
        master,slave=pty.openpty();tty.setraw(slave);tty_path=os.ttyname(slave)
        marker_r,marker_w=os.pipe();gate_r,gate_w=os.pipe()
        env=dict(os.environ,LD_PRELOAD=shim,K2_TEST_FAULT_TTY=tty_path,
                 K2_TEST_FAULT_MODE="slow_log",K2_TEST_LOG_MARKER_FD=str(marker_w),K2_TEST_LOG_GATE_FD=str(gate_r))
        with open(os.path.join(tmp,"stderr.log"),"wb") as log:
            process=subprocess.Popen([binary,"--emulator-protocol",tty_path,endpoint,
                "--host-pty-test","--log-file",os.path.join(tmp,"missing","k2-hardware-bus.log")],
                env=env,stderr=log,pass_fds=(marker_w,gate_r))
            os.close(marker_w);os.close(gate_r)
            client=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET);client.settimeout(1)
            try:
                assert select.select([marker_r],[],[],2)[0] and os.read(marker_r,1)==b"1"
                # The inherited regular stderr writer is blocked until the
                # gate below. Reactor must complete IPC and actual UART now.
                until=time.monotonic()+1
                while not os.path.exists(endpoint):
                    assert time.monotonic()<until and process.poll() is None;time.sleep(.002)
                client.connect(endpoint)
                def call(kind,id,payload):
                    client.sendall(_encode(kind,id,payload));return _decode(client.recv(2048))
                _,gen,*_=HELLO_SNAPSHOT.unpack(call(HELLO,1,b"K")[3])
                assert call(SET_CONTEXT,2,CONTEXT.pack(gen,1,0,1,1,1,1,1))[:3]==(COMPLETE,2,OK)
                client.sendall(_encode(REQUEST,3,TRANSACTION.pack(0,1,500,1,0,0,0,bytes(12),0)+build_485_body(1,0xa2)))
                assert select.select([master],[],[],1)[0]
                assert os.read(master,512)==build_485_frame(1,0xa2)
                reply=build_485_frame(1,0xa2,bytes([1,0,1])+bytes(11));os.write(master,reply)
                assert _decode(client.recv(2048))==(COMPLETE,3,OK,reply)
                health=call(10,4,b"\x03");assert health[:3]==(COMPLETE,4,OK)
                fields=struct.unpack("<23Q",health[3]);assert fields[20]&4 and fields[20]&16
                print("slow regular stderr gate held; native IPC/UART success")
            finally:
                os.write(gate_w,b"1");os.close(gate_w);os.close(marker_r)
                client.close();process.terminate();process.wait(timeout=3)
                os.close(master);os.close(slave)


if __name__=="__main__":
    for mode in ("delayed_temt","stuck_temt","partial","partial_error","stop_drain","rx_eio","rx_eof","rx_eagain","rx_eintr","send_eagain","send_eintr"):
        run(mode)
    test_slow_regular_stderr_not_reactor()
    test_partial_lifecycle_generation()
    test_actual_closing_corruption("motor_crc")
    test_actual_closing_corruption("side_truncated")
