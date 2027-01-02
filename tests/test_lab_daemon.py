# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
#
# This file may be distributed under the terms of the GNU General Public
# License version 3 or later.
#
# Part of K2 Unlocked Hardware Bus.
# Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

"""Actual native daemon + real Unix seqpacket + PTY wire fault injection."""
import os
import pty
import select
import socket
import struct
import subprocess
import tempfile
import threading
import time
import tty
import unittest
from pathlib import Path

from client.k2_hardware_bus import (
    LabClient, INVENTORY, QUERY_STATE, CANCEL, PING,
    OK, BUSY, INVALID, AMBIGUOUS, CANCELLED, DEFERRED, FENCED, encode,
)

BINARY = os.environ.get("K2_BUS_BIN", "build/k2-hardware-bus")


def crc(data):
    result = 0
    for b in data:
        result ^= b
        for _ in range(8):
            result = ((result << 1) ^ (7 if result & 128 else 0)) & 255
    return result


def frame(addr, fn, payload, status=0):
    body = bytes([addr, 3+len(payload), status, fn])+payload
    return b"\xf7"+body+bytes([crc(body[1:])])


def identity(addr, fn, number):
    return frame(addr, fn, bytes([1,0,number])+bytes(11))


class Fixture:
    def __init__(self, scenario, mode="--lab-read-only", allow_loss=False, quiet_us=None, model=None, policy=None, log_file=None, broken_stderr=False, diagnostic_trace=None, readiness_policy=None):
        self.scenario = scenario
        self.allow_loss = allow_loss
        self.directory = tempfile.TemporaryDirectory()
        self.socket = str(Path(self.directory.name)/"bus.sock")
        self.master, self.slave = pty.openpty()
        tty.setraw(self.slave)
        self.tty = os.ttyname(self.slave)
        self.requests = []
        self.stop = threading.Event()
        self.error = None
        self.log = tempfile.TemporaryFile("w+b")
        args=[BINARY, mode, self.tty, self.socket]
        args.append("--synthetic-pty")
        if policy is not None: args.extend(["--policy",str(policy)])
        if readiness_policy is not None: args.extend(["--readiness-policy",str(readiness_policy)])
        if log_file is not None: args.extend(["--log-file",str(log_file)])
        if quiet_us is not None: args.extend(["--quiet-us",str(quiet_us)])
        if model is not None: args.extend(["--emulator-model",model])
        env=None if diagnostic_trace is None else dict(os.environ,K2_BUS_TRACE="1" if diagnostic_trace else "0")
        if broken_stderr:
            reader,writer=os.pipe();os.close(reader)
            try:self.proc=subprocess.Popen(args,stdout=self.log,stderr=writer,env=env)
            finally:os.close(writer)
        else:
            self.proc = subprocess.Popen(args,stdout=self.log,stderr=self.log,env=env)
        self.thread = threading.Thread(target=self._wire, daemon=True)
        self.thread.start()
        for _ in range(100):
            if Path(self.socket).exists():
                return
            if self.proc.poll() is not None:
                break
            time.sleep(.01)
        self.close()
        raise RuntimeError("daemon failed startup")

    def _wire(self):
        buffer = bytearray()
        try:
            while not self.stop.is_set():
                readable, _, _ = select.select([self.master], [], [], .03)
                if not readable:
                    continue
                buffer.extend(os.read(self.master, 512))
                while len(buffer) >= 3 and len(buffer) >= buffer[2]+3:
                    size = buffer[2]+3
                    packet = bytes(buffer[:size])
                    del buffer[:size]
                    assert packet[0] == 0xf7 and packet[-1] == crc(packet[2:-1])
                    self.requests.append((packet[1], packet[4]))
                    self.scenario(self, packet[1], packet[4])
        except Exception as exc:
            self.error = exc

    def send(self, data):
        os.write(self.master, data)

    def close(self):
        self.stop.set()
        self.thread.join(timeout=1)
        self.proc.terminate()
        try:
            self.proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            self.proc.kill(); self.proc.wait()
        self.log.seek(0)
        output = self.log.read().decode(errors="replace")
        os.close(self.master); os.close(self.slave)
        self.log.close()
        self.directory.cleanup()
        if self.error:
            raise self.error
        if self.proc.returncode != 0 and not self.allow_loss:
            raise RuntimeError(f"daemon exited {self.proc.returncode}: {output}")

    def __enter__(self):
        return self

    def __exit__(self,*_):
        self.close()


class DaemonTests(unittest.TestCase):
    def test_addressed_target_no_extra_discovery(self):
        def script(f, addr, fn):
            self.assertEqual((addr, fn), (1, 0xa2))
            f.send(identity(addr, fn, 9))
        with Fixture(script) as f, LabClient(f.socket) as c:
            result = c.inventory(1)
            self.assertEqual(result["addressed"][0]["status"],"verified")
            self.assertEqual(result["addressed"][1]["status"],"unknown")
            self.assertEqual(result["rounds"],0)
            self.assertFalse(result["verified_ready"])
            self.assertEqual(f.requests,[(1,0xa2)])

    def test_late_multiresponder_repeated_dedup(self):
        def script(f, addr, fn):
            if fn == 0xa2 and addr == 1:
                f.send(identity(addr, fn, 9))
            if fn == 0xa1:
                # Multiple copies are not extra devices; delayed second unit
                # must remain inside the same physical collection lease.
                f.send(identity(addr, fn, 11)*3)
                time.sleep(.16)
                f.send(identity(addr, fn, 12))
        with Fixture(script) as f, LabClient(f.socket) as c:
            result = c.inventory(3)
            self.assertEqual(result["rounds"],1)
            self.assertEqual(len(result["unassigned"]),2)
            self.assertEqual(f.requests,[(1,0xa2),(2,0xa2),(3,0xa2),(4,0xa2),(254,0xa1)])
            # Reopening same ambiguous conversation isn't silently permitted.
            ident = c.submit(INVENTORY,b"\x03")
            self.assertEqual(c.receive()[:2],(ident,AMBIGUOUS))

    def test_discovery_exceeds_capacity_fails_closed(self):
        def script(f, addr, fn):
            if fn == 0xa1:
                f.send(identity(addr,fn,1)+identity(addr,fn,2))
        with Fixture(script,allow_loss=True) as f, LabClient(f.socket) as c:
            c.submit(INVENTORY,b"\x01")
            # Surplus global collection is now persisted fail-closed;
            # diagnostic principal receives EOF rather than reusable state.
            with self.assertRaises(ValueError): c.receive()
            self.assertNotIn((254,0xa0),f.requests)

    def test_fragmented_frame_and_state_validation(self):
        def script(f, addr, fn):
            if fn == 0xa2:
                reply=identity(addr,fn,9)
                f.send(reply[:3])
                time.sleep(.01)
                f.send(reply[3:])
            if fn==0x0a:
                f.send(frame(addr,fn,bytes([20,40,0,0,0,0])))
        with Fixture(script) as f, LabClient(f.socket) as c:
            c.inventory(1)
            self.assertEqual(len(c.box_state(1)),12)
            self.assertEqual(f.requests,[(1,0xa2),(1,0x0a)])

    def test_old_four_byte_status_is_not_valid_normal_state(self):
        def script(f,addr,fn):
            if fn==0xa2: f.send(identity(addr,fn,9))
            if fn==0x0a: f.send(frame(addr,fn,bytes([20,40,0,0])))
        with Fixture(script) as f, LabClient(f.socket) as c:
            c.inventory(1)
            ident=c.submit(QUERY_STATE,b"\x01")
            self.assertEqual(c.receive()[:2],(ident,AMBIGUOUS))
            self.assertEqual(f.requests,[(1,0xa2),(1,0x0a)])

    def test_competing_inventory_and_cancel_active(self):
        def script(f,addr,fn):
            if fn==0xa2:
                time.sleep(.12)
                f.send(identity(addr,fn,9))
        with Fixture(script) as f, LabClient(f.socket) as a, LabClient(f.socket) as b:
            aid=a.submit(INVENTORY,b"\x01")
            for _ in range(100):
                if f.requests: break
                time.sleep(.001)
            bid=b.submit(INVENTORY,b"\x01")
            self.assertEqual(b.receive()[:2],(bid,BUSY))
            cancel=a.submit(CANCEL,aid.to_bytes(8,"little"))
            replies={a.receive()[:2],a.receive()[:2]}
            self.assertEqual(replies,{(cancel,OK),(aid,CANCELLED)})
            self.assertEqual(f.requests,[(1,0xa2)])

    def test_unknown_operation_never_transmitted(self):
        with Fixture(lambda *_: self.fail("unexpected TX")) as f, LabClient(f.socket) as c:
            ident=c.submit(42,b"\x01")
            self.assertEqual(c.receive()[:2],(ident,INVALID))
            self.assertFalse(f.requests)

    def test_bad_ipc_disconnect_no_tx(self):
        with Fixture(lambda *_: self.fail("unexpected TX")) as f:
            sock=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET)
            sock.settimeout(2)
            sock.connect(f.socket)
            sock.sendall(encode(PING,1))
            self.assertEqual(sock.recv(2048),b"")
            sock.close()

    def test_persistent_storm_faults_instead_of_regranting_wire(self):
        flood_stop=threading.Event()
        flood_thread=None
        def script(f,addr,fn):
            nonlocal flood_thread
            f.send(identity(addr,fn,9))
            def flood():
                data=frame(0x22,0,b"\x01")*8
                while not flood_stop.is_set():
                    try:
                        f.send(data)
                    except OSError:
                        return
                    time.sleep(.002)
            flood_thread=threading.Thread(target=flood,daemon=True)
            flood_thread.start()
        with Fixture(script,allow_loss=True) as f, LabClient(f.socket) as c:
            c.submit(INVENTORY,b"\x01")
            started=time.monotonic()
            try:
                self.assertEqual(c.sock.recv(2048),b"")
                self.assertLess(time.monotonic()-started,1)
                self.assertEqual(f.requests,[(1,0xa2)])
            finally:
                flood_stop.set()
                if flood_thread: flood_thread.join(1)


class SocketOwnershipTests(unittest.TestCase):
    def test_stale_same_uid_socket_recovered_without_unlinking_live_endpoint(self):
        with tempfile.TemporaryDirectory() as directory:
            path=str(Path(directory)/"bus.sock")
            master,slave=pty.openpty()
            tty_path=os.ttyname(slave)
            # An orphan without journal is not clean. Establish an exact
            # clean journal first, then simulate a stale endpoint only.
            first=subprocess.Popen([BINARY,"--lab-read-only",tty_path,path,"--synthetic-pty"],
                                   stderr=subprocess.DEVNULL)
            for _ in range(100):
                if Path(path).exists(): break
                time.sleep(.01)
            first.terminate();self.assertEqual(first.wait(timeout=2),0)
            import fcntl,termios
            fcntl.ioctl(slave,termios.TIOCNXCL)
            old=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET)
            old.bind(path)
            old.close()
            proc=subprocess.Popen([BINARY,"--lab-read-only",tty_path,path,"--synthetic-pty"],
                                  stderr=subprocess.DEVNULL)
            try:
                for _ in range(100):
                    try:
                        with LabClient(path):
                            break
                    except OSError:
                        time.sleep(.01)
                else: self.fail("stale endpoint was not recovered")
                master2,slave2=pty.openpty()
                try:
                    duplicate=subprocess.run([BINARY,"--lab-read-only",
                        os.ttyname(slave2),path,"--synthetic-pty"],capture_output=True,timeout=2)
                    self.assertNotEqual(duplicate.returncode,0)
                    with LabClient(path): pass
                finally:
                    os.close(master2);os.close(slave2)
            finally:
                proc.terminate();proc.wait(timeout=2)
                os.close(master);os.close(slave)

    def test_alternate_socket_same_device_refused(self):
        with Fixture(lambda *args: None) as f:
            alternate=str(Path(f.directory.name)/"alternate.sock")
            proc=subprocess.run([BINARY,"--lab-read-only",f.tty,alternate,
                                 "--synthetic-pty"],capture_output=True,timeout=2)
            self.assertNotEqual(proc.returncode,0)
            self.assertFalse(Path(alternate).exists())
            with LabClient(f.socket): pass

    def test_non_attested_lab_invocation_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            master,slave=pty.openpty()
            try:
                path=str(Path(directory)/"bus.sock")
                proc=subprocess.run([BINARY,"--emulator-protocol",os.ttyname(slave),
                                     path,"--emulator-model","plus"],
                                    capture_output=True,timeout=2)
                self.assertEqual(proc.returncode,2)
                self.assertFalse(Path(path).exists())
                self.assertFalse(select.select([master],[],[],.02)[0])
            finally:
                os.close(master);os.close(slave)

    def test_world_writable_socket_parent_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            os.chmod(directory,0o777)
            master,slave=pty.openpty()
            try:
                path=str(Path(directory)/"bus.sock")
                proc=subprocess.run([BINARY,"--lab-read-only",os.ttyname(slave),path,"--synthetic-pty"],
                                    capture_output=True,timeout=2)
                self.assertNotEqual(proc.returncode,0)
                self.assertFalse(Path(path).exists())
            finally:
                os.close(master);os.close(slave)


class MixedAbiTests(unittest.TestCase):
    @unittest.skipUnless(os.environ.get("K2_OLD_BUS_BIN"),"set exact ABI1 executable")
    def test_new_abi_refused_by_actual_old_daemon_no_wire(self):
        global BINARY
        new_binary=BINARY
        try:
            BINARY=os.environ["K2_OLD_BUS_BIN"]
            with Fixture(lambda *_:self.fail("unexpected wire request"),
                         "--emulator-protocol",allow_loss=True) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as new:
                    new.settimeout(1);new.connect(f.socket)
                    new.sendall(encode(1,1,b"K"))
                    self.assertEqual(new.recv(2048),b"")
                self.assertEqual(f.requests,[])
        finally:
            BINARY=new_binary


class CompatibilityTests(unittest.TestCase):
    def setUp(self):
        self.fixture = Fixture(self.wire, "--emulator-protocol", allow_loss=True)
        self.sock = socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET)
        self.sock.settimeout(2)
        self.sock.connect(self.fixture.socket)
        self.ident = 0
        self.generation = struct.unpack_from("<QQ",self.rpc(1,b"K")[1])[1]

    def tearDown(self):
        self.sock.close()
        self.fixture.close()

    def wire(self, fixture, addr, fn):
        self.assertEqual((addr,fn),(1,0xa2))
        fixture.send(identity(addr,fn,7))

    def rpc(self,kind,payload=b""):
        from client.k2_hardware_bus import decode
        self.ident += 1
        self.sock.sendall(encode(kind,self.ident,payload))
        ident,status,data=decode(self.sock.recv(2048))
        self.assertEqual(ident,self.ident)
        return status,data

    def context(self,rev=1):
        return self.rpc(9,struct.pack("<QQIQQQQQ",self.generation,rev,0,1,1,1,1,1))

    def request(self,rev,body,token=0):
        return self.rpc(6,struct.pack("<QQIBBB",token,rev,500,1,0,0)+bytes(14)+body)

    def test_stale_or_unregistered_context_never_transmits(self):
        body=bytes([1,3,0,0xa2])
        self.assertEqual(self.request(1,body)[0],INVALID)
        self.assertEqual(self.context(2)[0],OK)
        self.assertEqual(self.request(1,body)[0],INVALID)
        self.assertFalse(self.fixture.requests)
        result,data=self.request(2,body)
        self.assertEqual(result,OK)
        self.assertEqual(data,identity(1,0xa2,7))

    def test_session_and_mutation_fail_closed(self):
        self.assertEqual(self.context()[0],OK)
        payload=struct.pack("<QQQB",17,1,self.generation,0)
        self.assertEqual(self.rpc(7,payload)[0],OK)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]),token=99)[0],INVALID)
        # Even with the right session token, direct mutation is unavailable.
        self.assertEqual(self.request(1,bytes([255,4,0,0x0e,1]),token=17)[0],INVALID)
        self.assertFalse(self.fixture.requests)
        self.assertEqual(self.rpc(8,payload)[0],OK)

    def test_critical_queue_precedes_ordinary_at_next_lease(self):
        from client.k2_hardware_bus import decode
        gate=threading.Event()
        def wire(f,addr,fn):
            if addr==1:
                gate.wait(1)
                f.send(identity(addr,fn,7))
            elif addr==0x81:
                f.send(frame(addr,fn,bytes(8)))
            else:
                f.send(identity(addr,fn,8))
        self.fixture.scenario=wire
        flags=(1<<6)|(1<<8)|(1<<16)
        self.assertEqual(self.rpc(9,struct.pack("<QQIQQQQQ",self.generation,1,flags,1,1,1,1,1))[0],OK)
        def submit(body):
            self.ident+=1
            self.sock.sendall(encode(6,self.ident,struct.pack("<QQIBBB",0,1,500,1,0,0)+bytes(14)+body))
            return self.ident
        first=submit(bytes([1,3,0,0xa2]))
        for _ in range(100):
            if self.fixture.requests: break
            time.sleep(.001)
        ordinary=submit(bytes([2,3,0,0xa2]))
        critical=submit(bytes([0x81,4,0,0x0c,11]))
        gate.set()
        ids=[]
        for _ in range(3):
            ident,status,_=decode(self.sock.recv(2048))
            self.assertEqual(status,OK)
            ids.append(ident)
        self.assertEqual(ids,[first,critical,ordinary])
        self.assertEqual(self.fixture.requests,[(1,0xa2),(0x81,0x0c),(2,0xa2)])

    def test_session_queued_behind_active_wire_not_polling(self):
        from client.k2_hardware_bus import decode
        gate=threading.Event()
        def wire(f,addr,fn):
            if addr==1: gate.wait(1)
            f.send(identity(addr,fn,addr))
        self.fixture.scenario=wire
        self.assertEqual(self.context()[0],OK)
        def submit(kind,payload):
            self.ident+=1
            self.sock.sendall(encode(kind,self.ident,payload))
            return self.ident
        def request(addr,token=0,flags=0):
            return struct.pack("<QQIBBB",token,1,500,1,flags,0)+bytes(14)+bytes([addr,3,0,0xa2])
        req=submit(6,request(1))
        for _ in range(100):
            if self.fixture.requests: break
            time.sleep(.001)
        session=struct.pack("<QQQB",17,1,self.generation,0)
        begin=submit(7,session)
        gate.set()
        self.assertEqual(decode(self.sock.recv(2048))[:2],(req,OK))
        self.assertEqual(decode(self.sock.recv(2048))[:2],(begin,OK))
        # An unrelated ordinary request stays queued, an idle-only
        # request returns BUSY without wire activity.
        ordinary=submit(6,request(2))
        idle=submit(6,request(3,flags=1))
        self.assertEqual(decode(self.sock.recv(2048))[:2],(idle,BUSY))
        own=submit(6,request(4,17))
        self.assertEqual(decode(self.sock.recv(2048))[:2],(own,OK))
        end=submit(8,session)
        self.assertEqual(decode(self.sock.recv(2048))[:2],(end,OK))
        self.assertEqual(decode(self.sock.recv(2048))[:2],(ordinary,OK))
        self.assertEqual(self.fixture.requests,[(1,0xa2),(4,0xa2),(2,0xa2)])

    def test_raw_diagnostic_no_wire_while_klipper_owns_bus(self):
        from client.k2_hardware_bus import decode
        self.assertEqual(self.context()[0],OK)
        with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as other:
            other.settimeout(2)
            other.connect(self.fixture.socket)
            other.sendall(encode(1,1))
            self.assertEqual(decode(other.recv(2048))[:2],(1,OK))
            other.sendall(encode(2,2,b"\x01"))
            self.assertEqual(decode(other.recv(2048))[:2],(2,INVALID))
            other.sendall(encode(5,3,b"\x01"))
            self.assertEqual(decode(other.recv(2048))[:2],(3,INVALID))
        self.assertFalse(self.fixture.requests)

    def test_valid_reply_followed_by_bad_crc_during_closure(self):
        def wire(f,addr,fn):
            valid=identity(addr,fn,7)
            bad=valid[:-1]+bytes([valid[-1]^1])
            f.send(valid+bad)
        self.fixture.scenario=wire
        self.assertEqual(self.context()[0],OK)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],AMBIGUOUS)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],FENCED)
        self.assertEqual(self.fixture.requests,[(1,0xa2)])

    def test_two_correlated_read_replies_not_unique(self):
        self.fixture.scenario=lambda f,a,fn:f.send(identity(a,fn,7)+identity(a,fn,8))
        self.assertEqual(self.context()[0],OK)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],AMBIGUOUS)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],FENCED)
        self.assertEqual(self.fixture.requests,[(1,0xa2)])

    def test_valid_read_followed_by_raw_noise_not_closed_success(self):
        self.fixture.scenario=lambda f,a,fn:f.send(identity(a,fn,7)+b"\x99")
        self.assertEqual(self.context()[0],OK)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],AMBIGUOUS)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],FENCED)
        self.assertEqual(self.fixture.requests,[(1,0xa2)])

    def test_stale_foreign_protection_before_current_read_not_new_global_fault(self):
        def wire(f,addr,fn):
            f.send(frame(0x83,0x0c,bytes([1])+bytes(7),status=2))
            f.send(identity(addr,fn,7))
        self.fixture.scenario=wire
        self.assertEqual(self.context()[0],OK)
        status,reply=self.request(1,bytes([1,3,0,0xa2]))
        self.assertEqual((status,reply),(OK,identity(1,0xa2,7)))
        self.assertEqual(self.fixture.requests,[(1,0xa2)])

    def test_read_crc_then_valid_recovers_without_new_wire_attempt(self):
        def wire(f,addr,fn):
            valid=identity(addr,fn,7)
            bad=valid[:-1]+bytes([valid[-1]^1])
            f.send(bad+valid)
        self.fixture.scenario=wire
        self.assertEqual(self.context()[0],OK)
        for addr in (1,1,2):
            status,reply=self.request(1,bytes([addr,3,0,0xa2]))
            self.assertEqual((status,reply),(OK,identity(addr,0xa2,7)))
        self.assertEqual(self.fixture.requests,[(1,0xa2),(1,0xa2),(2,0xa2)])
        status,payload=self.rpc(10,b"\x02")
        self.assertEqual(status,OK)
        self.assertEqual(struct.unpack("<19Q",payload)[14],3)

    def _prevalid_foreign_event(self,before):
        def wire(f,addr,fn):
            valid=identity(addr,fn,7);bad=valid[:-1]+bytes([valid[-1]^1])
            event=frame(0x83,0x0c,bytes([1])+bytes(7),status=2)
            f.send(bad+event+valid if before else bad+valid+event)
        self.fixture.scenario=wire
        self.assertEqual(self.context()[0],OK)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],AMBIGUOUS)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],FENCED)
        self.assertEqual(self.fixture.requests,[(1,0xa2)])

    def test_foreign_safety_event_before_valid_blocks_prevalid_recovery(self):
        self._prevalid_foreign_event(True)

    def test_foreign_safety_event_after_valid_blocks_prevalid_recovery(self):
        self._prevalid_foreign_event(False)

    def test_corrupt_then_valid_read_revoked_identity_scope_not_recovered(self):
        from client.k2_hardware_bus import decode
        gate=threading.Event()
        bad_sent=threading.Event()
        def wire(f,addr,fn):
            valid=identity(addr,fn,7)
            f.send(valid[:-1]+bytes([valid[-1]^1]))
            bad_sent.set()
            if gate.wait(1):f.send(valid)
        self.fixture.scenario=wire
        self.assertEqual(self.context()[0],OK)
        self.ident+=1
        read_id=self.ident
        self.sock.sendall(encode(6,read_id,struct.pack("<QQIBBB",0,1,500,1,0,0)+bytes(14)+bytes([1,3,0,0xa2])))
        try:
            self.assertTrue(bad_sent.wait(1))
            self.assertEqual(self.rpc(9,struct.pack("<QQIQQQQQ",self.generation,2,0,1,1,1,1,2))[0],OK)
        finally:gate.set()
        self.assertEqual(decode(self.sock.recv(2048))[:2],(read_id,AMBIGUOUS))
        self.assertEqual(self.request(2,bytes([1,3,0,0xa2]))[0],FENCED)
        self.assertEqual(self.fixture.requests,[(1,0xa2)])

    def test_crc_only_remains_fenced_no_retry_other_key_eligible(self):
        def wire(f,addr,fn):
            valid=identity(addr,fn,7)
            f.send(valid[:-1]+bytes([valid[-1]^1]) if addr==1 else valid)
        self.fixture.scenario=wire
        self.assertEqual(self.context()[0],OK)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],AMBIGUOUS)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],FENCED)
        self.assertEqual(self.request(1,bytes([2,3,0,0xa2]))[0],OK)
        self.assertEqual(self.fixture.requests,[(1,0xa2),(2,0xa2)])

    def test_pretransmission_busy_defers_no_tx_same_key_after_quiet(self):
        self.assertEqual(self.context()[0],OK)
        chatter=threading.Event()
        def flood():
            while not chatter.is_set():
                self.fixture.send(frame(0x22,0,b"\x01"))
                time.sleep(.001)
        actor=threading.Thread(target=flood)
        actor.start()
        try:
            time.sleep(.02)
            self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],DEFERRED)
            self.assertEqual(self.fixture.requests,[])
        finally:
            chatter.set();actor.join(1)
        self.assertEqual(self.request(1,bytes([1,3,0,0xa2]))[0],OK)
        self.assertEqual(self.fixture.requests,[(1,0xa2)])

    def test_old_abi_rejected_no_wire(self):
        for version in (1,2,3):
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as old:
                old.settimeout(1);old.connect(self.fixture.socket)
                request=bytearray(encode(1,77,b"K"));request[2]=version
                old.sendall(request)
                self.assertEqual(old.recv(2048),b"")
        self.assertEqual(self.fixture.requests,[])

    def test_waiting_session_blocks_idle_only_before_grant(self):
        from client.k2_hardware_bus import decode
        gate=threading.Event()
        def wire(f,addr,fn):
            gate.wait(1); f.send(identity(addr,fn,7))
        self.fixture.scenario=wire
        self.assertEqual(self.context()[0],OK)
        def submit(kind,payload):
            self.ident+=1
            self.sock.sendall(encode(kind,self.ident,payload))
            return self.ident
        body=lambda a,flags: struct.pack("<QQIBBB",0,1,500,1,flags,0)+bytes(14)+bytes([a,3,0,0xa2])
        req=submit(6,body(1,0))
        for _ in range(100):
            if self.fixture.requests: break
            time.sleep(.001)
        session=struct.pack("<QQQB",19,1,self.generation,0)
        begin=submit(7,session)
        idle=submit(6,body(2,1))
        self.assertEqual(decode(self.sock.recv(2048))[:2],(idle,BUSY))
        gate.set()
        self.assertEqual(decode(self.sock.recv(2048))[:2],(req,OK))
        self.assertEqual(decode(self.sock.recv(2048))[:2],(begin,OK))
        self.assertEqual(self.rpc(8,session)[0],OK)
        self.assertEqual(self.fixture.requests,[(1,0xa2)])

    def test_second_klipper_principal_rejected(self):
        from client.k2_hardware_bus import decode
        with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as other:
            other.settimeout(2)
            other.connect(self.fixture.socket)
            other.sendall(encode(1,1,b"K"))
            self.assertEqual(decode(other.recv(2048))[:2],(1,INVALID))


class FiniteChatterClosureTests(unittest.TestCase):
    def replay(self,case,policy=None):
        from client.native_test_abi import _decode, FAULT_EVENT, FAULT
        began=threading.Event()
        finish=threading.Event()
        def wire(f,addr,fn):
            if fn==0xa2:
                f.send(identity(addr,fn,7))
                return
            if fn!=0x0a:self.fail("unexpected TX while original lease is held")
            state=frame(addr,fn,bytes([25,34,0,0,0,0]))
            if case=="fault_state":
                state=frame(addr,fn,bytes(4),status=0x30)
            if case=="multilane":
                state=frame(addr,fn,bytes([25,34,0,0,3,0]))
            f.send(state)
            began.set()
            start=time.monotonic()
            duration=.30 if case=="persistent" else .10
            while time.monotonic()-start<duration and not finish.is_set():
                f.send(frame(0x22,0,b"\x01"))
                if time.monotonic()-start>.025 and case in ("unrelated_path_event","unrelated_motor_fault"):
                    if case=="unrelated_path_event":
                        f.send(frame(2,0x0a,bytes(4),status=0x30))
                    else:
                        f.send(frame(0x83,0x0c,bytes([1])+bytes(7),status=2))
                    return
                if time.monotonic()-start>.065:
                    if case=="partial":
                        f.send(b"\xf7\x22");return
                    if case=="duplicate":
                        f.send(state);return
                    if case=="crc":
                        bad=frame(0x22,0,b"\x01")
                        f.send(bad[:-1]+bytes([bad[-1]^1]));return
                    if case=="unknown_chatter":
                        f.send(frame(0x66,0,b"\x01"));return
                time.sleep(.002)
        with Fixture(wire,"--emulator-protocol",allow_loss=True,policy=policy) as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(3);sock.connect(f.socket)
                def call(id,kind,payload):
                    sock.sendall(encode(kind,id,payload))
                    return _decode(sock.recv(2048))
                _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                flags=(1<<6)|(1<<16)
                self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,flags,1,1,1,1,1))[2],OK)
                body=lambda a,fn,header=0:bytes([a,3,header,fn])
                def req(b,ms=500,rev=1):
                    return struct.pack("<QQIBBB",0,rev,ms,1,0,0)+bytes(14)+b
                self.assertEqual(call(3,6,req(body(1,0xa2)))[2],OK)
                ms=120 if case=="persistent" else 500
                start=time.monotonic()
                sock.sendall(encode(6,4,req(body(1,0x0a,0xff),ms)))
                self.assertTrue(began.wait(1))
                if case in ("critical","revoked","identity_epoch","path_epoch","operation_epoch"):
                    # Allow the base 50ms boundary to pass while the
                    # original response budget is still outstanding.
                    time.sleep(.07)
                    if case=="critical":
                        critical=bytes([0x83,4,0,0x0c,11])
                        sock.sendall(encode(6,5,req(critical,1000)))
                    else:
                        epochs=(2,1,1,1) if case=="revoked" else (
                            1,2 if case=="operation_epoch" else 1,
                            2 if case=="path_epoch" else 1,2 if case=="identity_epoch" else 1)
                        sock.sendall(encode(9,5,struct.pack("<QQIQQQQQ",gen,2,flags,1,*epochs)))
                try:
                    first=_decode(sock.recv(2048))
                    if case in ("revoked","identity_epoch","path_epoch","operation_epoch") and first[:3]==(128,5,OK):
                        first=_decode(sock.recv(2048))
                    if case=="finite" and policy is None:
                        self.assertEqual(first[:3],(128,4,OK))
                        self.assertGreater(time.monotonic()-start,.075)
                        self.assertLess(time.monotonic()-start,.5)
                        self.assertEqual(struct.unpack("<19Q",call(6,10,b"\x02")[3])[18],1)
                    else:
                        reason=11 if case in ("unrelated_path_event","unrelated_motor_fault") else (
                            5 if case in ("revoked","identity_epoch","path_epoch","operation_epoch") else 4)
                        self.assertEqual((first[0],first[2],first[3][-1]),(FAULT_EVENT,FAULT,reason))
                        if case=="persistent":
                            self.assertLess(time.monotonic()-start,.25,
                                            "persistent chatter must not slide the original deadline")
                finally:finish.set()
                self.assertEqual(f.requests,[(1,0xa2),(1,0x0a)])

    def replay_optional_or_periodic(self,case):
        from client.native_test_abi import _decode, FAULT_EVENT, FAULT
        side=case=="side"
        fault=case=="periodic_fault"
        a,fn=(0x11,2) if side else (0x83,0x0c)
        body=bytes([a,3,0xff,fn]) if side else bytes([a,4,0,fn,11])
        answer=frame(a,fn,b"unknown") if side else frame(
            a,fn,bytes([1])+bytes(7) if fault else bytes(8),status=2 if fault else 0)
        stop=threading.Event()
        def wire(f,addr,func):
            self.assertEqual((addr,func),(a,fn))
            f.send(answer)
            end=time.monotonic()+.10
            while time.monotonic()<end and not stop.is_set():
                f.send(frame(0x22,0,b"\x01"));time.sleep(.002)
        with Fixture(wire,"--emulator-protocol",allow_loss=True) as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(2);sock.connect(f.socket)
                def call(id,kind,payload):
                    sock.sendall(encode(kind,id,payload))
                    return _decode(sock.recv(2048))
                _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                flags=(1<<6)|(1<<7)|(1<<8)|(1<<16)
                self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,flags,1,1,1,1,1))[2],OK)
                start=time.monotonic()
                try:
                    result=call(3,6,struct.pack("<QQIBBB",0,1,500 if side else 1000,1,0 if side else 8,0)+bytes(14)+body)
                    if fault:
                        self.assertEqual((result[0],result[2],result[3][-1]),(FAULT_EVENT,FAULT,4))
                    else:
                        self.assertEqual(result,(128,3,OK,answer))
                        self.assertGreater(time.monotonic()-start,.075)
                        self.assertEqual(struct.unpack("<19Q",call(4,10,b"\x02")[3])[18],1)
                finally:stop.set()
                self.assertEqual(f.requests,[(a,fn)])

    def replay_complete_trailing(self,case,policy=None):
        from client.native_test_abi import _decode
        side=case=="side"
        motor=case not in ("cfs","cfs_revoked","cfs_multilane","side")
        a,fn=(0x11,2) if side else (0x84,0x0c) if motor else (1,0x0a)
        body=bytes([a,4,0,fn,11]) if motor else bytes([a,3,0xff,fn])
        answer=frame(a,fn,b"unknown" if side else bytes(8) if motor else bytes([25,34,0,0,0,0]))
        if case=="nonhealthy":answer=frame(a,fn,bytes([1])+bytes(7),status=2)
        if case=="cfs_multilane":answer=frame(a,fn,bytes([25,34,0,0,3,0]))
        sent=threading.Event();gate=threading.Event()
        def wire(f,addr,func):
            if func==0xa2:f.send(identity(addr,func,7));return
            self.assertEqual((addr,func),(a,fn))
            f.send(answer)
            if case=="cfs_revoked":
                sent.set();self.assertTrue(gate.wait(1))
            else:time.sleep(.001)
            bad=answer[:-1]+bytes([answer[-1]^1])
            if case=="partial":f.send(bad[:4]);return
            if case=="raw":f.send(b"\x99");return
            if case=="duplicate":f.send(answer);return
            if case=="foreign_event":
                f.send(bad+frame(0x83,0x0c,bytes([1])+bytes(7),status=2));return
            if case=="second_bad":f.send(bad+bad);return
            f.send(bad)
        with Fixture(wire,"--emulator-protocol",allow_loss=True,policy=policy) as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(2);sock.connect(f.socket)
                def call(id,kind,payload):
                    sock.sendall(encode(kind,id,payload));return _decode(sock.recv(2048))
                _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                flags=(1<<6)|(1<<7)|(1<<8)|(1<<16)
                context=lambda rev,path=1:struct.pack("<QQIQQQQQ",gen,rev,flags,1,1,1,path,1)
                self.assertEqual(call(2,9,context(1))[2],OK)
                def req(b,rev=1,periodic=False):return struct.pack("<QQIBBB",0,rev,1000 if motor else 500,1,8 if periodic else 0,0)+bytes(14)+b
                id=3
                if not motor and not side:
                    self.assertEqual(call(id,6,req(bytes([1,3,0,0xa2])))[2],OK);id+=1
                sock.sendall(encode(6,id,req(body,periodic=motor and case!="nonperiodic")))
                if case=="cfs_revoked":
                    self.assertTrue(sent.wait(1))
                    sock.sendall(encode(9,id+1,context(2,2)))
                    self.assertEqual(_decode(sock.recv(2048))[:3],(128,id+1,OK));gate.set()
                result=_decode(sock.recv(2048))
                positive=case in ("periodic","cfs","side") and policy is None
                if positive:
                    self.assertEqual(result,(128,id,OK,answer))
                    self.assertEqual(call(id+1,6,req(body,periodic=motor))[2],OK)
                    self.assertEqual(struct.unpack("<19Q",call(id+2,10,b"\x02")[3])[14],2)
                    self.assertEqual(f.requests,[(a,fn),(a,fn)] if motor or side else [(1,0xa2),(a,fn),(a,fn)])
                elif case=="partial":
                    self.assertEqual(result[0],130) # unclosed wire fault
                    self.assertEqual(f.requests,[(a,fn)])
                else:
                    self.assertEqual(result[:3],(128,id,AMBIGUOUS))
                    self.assertEqual(call(id+2,6,req(body,rev=2 if case=="cfs_revoked" else 1,periodic=motor and case!="nonperiodic"))[2],FENCED)
                    self.assertEqual(f.requests,[(a,fn)] if motor or side else [(1,0xa2),(a,fn)])

    def test_healthy_periodic_complete_trailing_crc_recovery(self):
        self.replay_complete_trailing("periodic")

    def test_healthy_optional_side_complete_trailing_crc_recovery(self):
        self.replay_complete_trailing("side")

    def test_healthy_cfs_complete_trailing_crc_recovery(self):
        self.replay_complete_trailing("cfs")

    def test_trailing_crc_strict_negative_classes(self):
        for case in ("nonperiodic","nonhealthy","partial","raw","duplicate","foreign_event","second_bad","cfs_revoked","cfs_multilane"):
            with self.subTest(case=case):self.replay_complete_trailing(case)

    def test_policy_disable_trailing_noise_changes_behavior_without_recompile(self):
        source=Path(os.environ["K2_BUS_POLICY"]).read_text()
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/"policy.conf"
            path.write_text(source.replace("motor-periodic-protection=prevalid,complete-trailing-noise,finite-chatter","motor-periodic-protection=prevalid,finite-chatter"))
            path.chmod(0o644)
            self.replay_complete_trailing("periodic",path)

    def test_policy_disable_finite_chatter_changes_behavior_without_recompile(self):
        source=Path(os.environ["K2_BUS_POLICY"]).read_text()
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/"policy.conf"
            path.write_text(source.replace("cfs-state=prevalid,complete-trailing-noise,finite-chatter","cfs-state=prevalid,complete-trailing-noise"))
            path.chmod(0o644)
            self.replay("finite",path)

    def test_policy_disable_prevalid_same_binary(self):
        from client.native_test_abi import _decode
        source=Path(os.environ["K2_BUS_POLICY"]).read_text()
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/"policy.conf";path.write_text(source.replace("cfs-identity=prevalid","cfs-identity=off"));path.chmod(0o644)
            def wire(f,a,fn):
                valid=identity(a,fn,7);f.send(valid[:-1]+bytes([valid[-1]^1])+valid)
            with Fixture(wire,"--emulator-protocol",allow_loss=True,policy=path) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                    sock.settimeout(2);sock.connect(f.socket)
                    def call(id,kind,payload):
                        sock.sendall(encode(kind,id,payload));return _decode(sock.recv(2048))
                    _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                    self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,0,1,1,1,1,1))[2],OK)
                    payload=struct.pack("<QQIBBB",0,1,500,1,0,0)+bytes(14)+bytes([1,3,0,0xa2])
                    self.assertEqual(call(3,6,payload)[2],AMBIGUOUS)
                    self.assertEqual(call(4,6,payload)[2],FENCED)
                    self.assertEqual(f.requests,[(1,0xa2)])

    def test_native_persistent_summary_only_and_terminal(self):
        from client.native_test_abi import _decode
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/"k2-hardware-bus.log"
            def wire(f,a,fn):
                valid=frame(a,fn,bytes(8));f.send(valid+valid[:-1]+bytes([valid[-1]^1]))
            with Fixture(wire,"--emulator-protocol",allow_loss=True,log_file=path,diagnostic_trace=False) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                    sock.settimeout(2);sock.connect(f.socket)
                    def call(id,kind,payload):
                        sock.sendall(encode(kind,id,payload));return _decode(sock.recv(2048))
                    _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                    self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,(1<<6)|(1<<16),1,1,1,1,1))[2],OK)
                    payload=struct.pack("<QQIBBB",0,1,1000,1,8,0)+bytes(14)+bytes([0x84,4,0,0x0c,11])
                    self.assertEqual(call(3,6,payload)[2],OK)
                    self.assertEqual(f.requests,[(0x84,0x0c)])
                # Deliberate principal disconnect triggers terminal fault.
                f.proc.wait(timeout=2)
            text=path.read_text()
            self.assertIn("event=transport_ready",text)
            self.assertIn("event=read_recovered_complete_trailing_crc",text)
            self.assertIn("event=transport_fault",text)
            lines=text.splitlines()
            detail=next(x for x in lines if "event=lease_detail" in x)
            recovery=next(x for x in lines if "event=lease_recovery_detail" in x)
            self.assertIn("gen=1 job=3",detail)
            self.assertIn("disposition=terminal",detail)
            self.assertIn("crc=1",detail)
            self.assertIn("outcome=0",recovery)
            self.assertIn("policy_class=3",recovery)
            self.assertIn("mode=2",recovery)
            self.assertRegex(recovery,r"first_bad_us=\d+ last_bad_us=\d+")
            self.assertIn("event=log_sink_final",text)
            self.assertRegex(text,r"event=request_completion .*job=3 .*status=0")
            self.assertIn("policy_version=1 policy_fnv64=",text)
            self.assertIn("build=",text)
            self.assertNotIn("event=lease_admit",text)
            self.assertNotIn("f7840b",text)

    def test_default_mixed_prevalid_trailing_recovery_sampling_pairs_details(self):
        from client.native_test_abi import _decode
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/"k2-hardware-bus.log"
            def wire(f,a,fn):
                good=frame(a,fn,bytes(8))
                bad=good[:-1]+bytes([good[-1]^1])
                f.send(bad+good if len(f.requests)<3 else good+bad)
            with Fixture(wire,"--emulator-protocol",allow_loss=True,log_file=path,diagnostic_trace=False) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                    sock.settimeout(2);sock.connect(f.socket)
                    def call(id,kind,payload):
                        sock.sendall(encode(kind,id,payload));return _decode(sock.recv(2048))
                    _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                    self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,(1<<6)|(1<<16),1,1,1,1,1))[2],OK)
                    payload=struct.pack("<QQIBBB",0,1,1000,1,8,0)+bytes(14)+bytes([0x84,4,0,0x0c,11])
                    for id in (3,4,5): self.assertEqual(call(id,6,payload)[2],OK)
                    self.assertEqual(f.requests,[(0x84,0x0c)]*3)
                f.proc.wait(timeout=2)
            records=path.read_text().splitlines()
            for id in (3,4,5):
                self.assertEqual(sum("event=lease_detail " in x and f"job={id} " in x for x in records),1)
                self.assertEqual(sum("event=lease_recovery_detail " in x and f"job={id} " in x for x in records),1)
            self.assertTrue(any("event=read_recovered_complete_trailing_crc" in x and "job=5 " in x for x in records))
            self.assertTrue(any("event=lease_recovery_detail" in x and "job=5 " in x and "mode=2 " in x for x in records))

    def test_default_generic_motor_refusal_correlates_active_lease(self):
        from client.native_test_abi import _decode
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/"k2-hardware-bus.log"
            gate,owned=threading.Event(),threading.Event()
            def wire(f,a,fn):
                owned.set()
                if gate.wait(2):
                    good=frame(a,fn,bytes(8))
                    bad=good[:-1]+bytes([good[-1]^1])
                    foreign=frame(0x82,0x0c,bytes([1])+bytes(7),status=2)
                    f.send(bad+foreign+good+good)
            with Fixture(wire,"--emulator-protocol",allow_loss=True,log_file=path,
                         diagnostic_trace=False) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                    sock.settimeout(3);sock.connect(f.socket)
                    def call(id,kind,payload):
                        sock.sendall(encode(kind,id,payload));return _decode(sock.recv(2048))
                    _,_,_,data=call(1,1,b"K");epoch,gen=struct.unpack_from("<QQ",data)
                    self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,(1<<6)|(1<<16),1,1,1,1,1))[2],OK)
                    def query(addr,rev):
                        return struct.pack("<QQIBBB",0,rev,1000,1,8,0)+bytes(14)+bytes([addr,4,0,0x0c,11])
                    sock.sendall(encode(6,3,query(0x81,1)))
                    try:
                        self.assertTrue(owned.wait(1))
                        self.assertEqual(call(4,6,query(0x82,2))[2],INVALID)
                    finally:gate.set()
                    self.assertEqual(_decode(sock.recv(2048))[2],AMBIGUOUS)
                    self.assertEqual(f.requests,[(0x81,0x0c)])
                f.proc.wait(timeout=2)
            lines=path.read_text().splitlines()
            denied=next(x for x in lines if "event=request_refused" in x)
            fields=dict(item.split("=",1) for item in denied.split()[1:])
            self.assertEqual((fields["epoch"],fields["gen"],fields["job"]),(str(epoch),str(gen),"4"))
            self.assertEqual((fields["address"],fields["fn"],fields["no_tx"]),(str(0x82),"12","1"))
            self.assertEqual((fields["active_job"],fields["active_gen"],fields["active_address"],fields["active_fn"]),
                             ("3",str(gen),str(0x81),"12"))
            detail=next(x for x in lines if "event=lease_detail" in x)
            for item in ("crc=1","foreign_event=1","duplicate=1","disposition=terminal"):
                self.assertIn(item,detail)
            self.assertRegex(path.read_text(),r"event=request_completion .*job=3 .*status=4")
            self.assertNotIn("event=lease_admit",path.read_text())

    def test_failed_lease_summary_correlates_persistent_event_order(self):
        from client.native_test_abi import _decode
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/"k2-hardware-bus.log"
            def wire(f,a,fn):
                valid=identity(a,fn,7)
                f.send(valid+valid+identity(a,fn,8)+valid[:-1]+bytes([valid[-1]^1])+identity(2,fn,8))
            with Fixture(wire,"--emulator-protocol",allow_loss=True,log_file=path) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                    sock.settimeout(2);sock.connect(f.socket)
                    def call(id,kind,payload):
                        sock.sendall(encode(kind,id,payload));return _decode(sock.recv(2048))
                    _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                    self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,0,1,1,1,1,1))[2],OK)
                    payload=struct.pack("<QQIBBB",0,1,500,1,0,0)+bytes(14)+bytes([1,3,0,0xa2])
                    self.assertEqual(call(3,6,payload)[2],AMBIGUOUS)
                    self.assertEqual(call(4,6,payload)[2],FENCED)
                    self.assertEqual(f.requests,[(1,0xa2)])
                f.proc.wait(timeout=2)
            lines=path.read_text().splitlines()
            detail=[(i,line) for i,line in enumerate(lines) if "event=lease_detail" in line]
            self.assertEqual(len(detail),1,lines)
            index,line=detail[0]
            fields=dict(item.split("=",1) for item in line.split()[1:])
            self.assertEqual(fields["job"],"3")
            self.assertEqual(fields["gen"],str(gen))
            self.assertEqual(fields["crc"],"1")
            self.assertEqual(fields["duplicate"],"1")
            self.assertEqual(fields["conflict"],"1")
            self.assertEqual(fields["rejected"],"1")
            self.assertEqual(fields["unmatched"],"1")
            self.assertGreaterEqual(int(fields["first_match_us"]),int(fields["first_rx_us"]))
            self.assertGreaterEqual(int(fields["tx_closed_us"]),0)
            self.assertTrue(any("event=lease_problem" in line for line in lines[:index]))
            self.assertTrue(any("event=transport_fault" in line for line in lines[index+1:]))
            self.assertNotIn(identity(1,0xa2,7).hex(),line)

    def test_foreign_event_detail_only_for_actual_blocked_recovery(self):
        from client.native_test_abi import _decode
        for case in ("before","after","ordinary"):
            with self.subTest(case=case), tempfile.TemporaryDirectory() as d:
                path=Path(d)/"k2-hardware-bus.log"
                def wire(f,a,fn):
                    valid=identity(a,fn,7)
                    bad=valid[:-1]+bytes([valid[-1]^1])
                    event=frame(0x83,0x0c,bytes([1])+bytes(7),status=2)
                    f.send(bad+event+valid if case=="before" else
                           bad+valid+event if case=="after" else event+valid)
                with Fixture(wire,"--emulator-protocol",allow_loss=True,log_file=path) as f:
                    with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                        sock.settimeout(2);sock.connect(f.socket)
                        def call(id,kind,payload):
                            sock.sendall(encode(kind,id,payload));return _decode(sock.recv(2048))
                        _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                        self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,0,1,1,1,1,1))[2],OK)
                        payload=struct.pack("<QQIBBB",0,1,500,1,0,0)+bytes(14)+bytes([1,3,0,0xa2])
                        self.assertEqual(call(3,6,payload)[2],OK if case=="ordinary" else AMBIGUOUS)
                        self.assertEqual(f.requests,[(1,0xa2)])
                    f.proc.wait(timeout=2)
                detail=[line for line in path.read_text().splitlines() if "event=lease_detail" in line]
                if case=="ordinary":
                    self.assertEqual(detail,[])
                else:
                    self.assertEqual(len(detail),1)
                    fields=dict(item.split("=",1) for item in detail[0].split()[1:])
                    self.assertEqual(fields["crc"],"1")
                    self.assertEqual(fields["unmatched"],"1")
                    self.assertEqual(fields["foreign_event"],"1")
                    self.assertEqual(fields["conflict"],"0")
                    self.assertEqual(int(fields["detail"],16),64)

    def test_bad_log_sink_does_not_deny_uart_and_never_follows_symlink(self):
        from client.native_test_abi import _decode
        with tempfile.TemporaryDirectory() as d:
            private=Path(d)/"private";private.write_text("sentinel")
            path=Path(d)/"k2-hardware-bus.log";path.symlink_to(private)
            with Fixture(lambda f,a,fn:f.send(identity(a,fn,7)),"--emulator-protocol",allow_loss=True,log_file=path) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                    sock.settimeout(2);sock.connect(f.socket)
                    def call(id,kind,payload):
                        sock.sendall(encode(kind,id,payload));return _decode(sock.recv(2048))
                    _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                    self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,0,1,1,1,1,1))[2],OK)
                    payload=struct.pack("<QQIBBB",0,1,500,1,0,0)+bytes(14)+bytes([1,3,0,0xa2])
                    self.assertEqual(call(3,6,payload)[2],OK)
                    self.assertEqual(f.requests,[(1,0xa2)])
                f.proc.wait(timeout=2)
                f.log.seek(0);self.assertIn(b"event=log_sink_unavailable",f.log.read())
            self.assertEqual(private.read_text(),"sentinel")

    def test_bad_log_sink_and_broken_stderr_never_sigpipe_bus(self):
        from client.native_test_abi import _decode
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/"missing"/"k2-hardware-bus.log"
            with Fixture(lambda f,a,fn:f.send(identity(a,fn,7)),"--emulator-protocol",allow_loss=True,log_file=path,broken_stderr=True) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                    sock.settimeout(2);sock.connect(f.socket)
                    def call(id,kind,payload):
                        sock.sendall(encode(kind,id,payload));return _decode(sock.recv(2048))
                    _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                    self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,0,1,1,1,1,1))[2],OK)
                    payload=struct.pack("<QQIBBB",0,1,500,1,0,0)+bytes(14)+bytes([1,3,0,0xa2])
                    self.assertEqual(call(3,6,payload)[2],OK)
                    self.assertIsNone(f.proc.poll())
                    self.assertEqual(f.requests,[(1,0xa2)])
                f.proc.wait(timeout=2)
                self.assertEqual(f.proc.returncode,1) # expected owner-loss fault, not SIGPIPE

    def test_policy_schema_invalid_before_uart_or_socket(self):
        source=Path(os.environ["K2_BUS_POLICY"]).read_text()
        cases={"version":source.replace("version=1","version=2"),
               "unknown":source+"new-family=prevalid\n", "duplicate":source+"belt-read=off\n",
               "missing":source.replace("belt-read=prevalid\n",""),
               "unsafe":source.replace("motor-protection=prevalid","motor-protection=complete-trailing-noise"),
               "retry":source.replace("belt-read=prevalid","belt-read=retry"),
               "duplicate-flag":source.replace("belt-read=prevalid","belt-read=prevalid,prevalid"),
               "blank":source+"\n", "truncated":source[:-1], "nul":source+"\x00\n", "oversize":source+"x"*2100}
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/"policy.conf";endpoint=Path(d)/"bus.sock"
            for name,content in (*cases.items(),("writable",source),("absent",None),("symlink",source)):
                with self.subTest(case=name):
                    path.unlink(missing_ok=True)
                    if content is not None:
                        if name=="symlink":
                            target=Path(d)/"target.conf";target.write_text(content);target.chmod(0o644);path.symlink_to(target)
                        else:path.write_text(content);path.chmod(0o666 if name=="writable" else 0o644)
                    master,slave=pty.openpty()
                    try:
                        proc=subprocess.run([BINARY,"--emulator-protocol",os.ttyname(slave),str(endpoint),"--synthetic-pty","--policy",str(path)],capture_output=True,timeout=2)
                        self.assertEqual(proc.returncode,2)
                        self.assertIn(b"policy",proc.stderr)
                        self.assertFalse(endpoint.exists())
                        self.assertFalse(select.select([master],[],[],0)[0])
                    finally:os.close(master);os.close(slave)

    def test_optional_side_cache_finite_chatter_closes(self):
        self.replay_optional_or_periodic("side")

    def test_explicit_periodic_healthy_protection_finite_chatter_closes(self):
        self.replay_optional_or_periodic("periodic")

    def test_periodic_closed_silence_is_typed_only_in_safe_print_context(self):
        from client.native_test_abi import _decode, PERIODIC_CLOSED_SILENCE, FENCED, TIMEOUT
        for case in ("silent_print", "foreign_fault", "crc", "idle", "homing", "active_path"):
            with self.subTest(case=case):
                def wire(f, addr, fn):
                    if fn == 0x0c:
                        if case == "foreign_fault":
                            f.send(frame(0x82, 0x0c, bytes([1])+bytes(7), status=2))
                        elif case == "crc":
                            bad=frame(addr, fn, bytes(8))
                            f.send(bad[:-1]+bytes([bad[-1]^1]))
                    elif fn == 5:
                        f.send(frame(addr, fn, bytes([0,1,1])))
                    else:
                        self.fail("unexpected wire operation")
                with Fixture(wire,"--emulator-protocol",allow_loss=True) as f:
                    with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                        sock.settimeout(3);sock.connect(f.socket)
                        def call(id,kind,payload):
                            sock.sendall(encode(kind,id,payload))
                            return _decode(sock.recv(2048))
                        _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                        flags=(1<<6)|(1<<16)|(1<<17)
                        flags |= 1 if case=="idle" else (1<<1)
                        if case=="homing": flags |= 1<<2
                        if case=="active_path": flags |= 1<<3
                        self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,flags,1,1,1,1,1))[2],OK)
                        def req(fn,payload,flag=0):
                            body=bytes([0x81,4,0,fn,payload])
                            return struct.pack("<QQIBBB",0,1,100,1,flag,0)+bytes(14)+body
                        result=call(3,6,req(0x0c,11,8))[2]
                        if case=="silent_print":
                            self.assertEqual(result,PERIODIC_CLOSED_SILENCE)
                        else:
                            self.assertNotEqual(result,PERIODIC_CLOSED_SILENCE)
                        self.assertEqual(call(4,6,req(0x0c,11,8))[2],FENCED)
                        # Distinct read is not a replay or clearance of original key.
                        if case=="silent_print":
                            self.assertEqual(call(5,6,req(5,4))[2],OK)
                            self.assertEqual(call(6,6,req(0x0c,11,8))[2],FENCED)
                            self.assertEqual(f.requests,[(0x81,0x0c),(0x81,5)])
                        else:
                            self.assertEqual(f.requests,[(0x81,0x0c)])

    def test_actual_periodic_protection_fault_never_extended(self):
        self.replay_optional_or_periodic("periodic_fault")

    def test_finite_unrelated_over_50ms_closes_before_original_deadline(self):
        self.replay("finite")

    def test_persistent_unrelated_past_original_deadline_fault(self):
        self.replay("persistent")

    def test_critical_pending_during_hold_fault_no_new_tx(self):
        self.replay("critical")

    def test_revoked_authority_during_hold_fault_no_new_tx(self):
        self.replay("revoked")

    def test_identity_epoch_only_revoked_during_hold_fault(self):
        self.replay("identity_epoch")

    def test_path_epoch_only_revoked_during_hold_fault(self):
        self.replay("path_epoch")

    def test_operation_epoch_only_revoked_during_hold_fault(self):
        self.replay("operation_epoch")

    def test_unrelated_cfs_path_event_in_trailing_candidate_fault(self):
        self.replay("unrelated_path_event")

    def test_unrelated_motor_fault_in_trailing_candidate_fault(self):
        self.replay("unrelated_motor_fault")

    def test_unknown_valid_trailing_frame_cannot_extend_hold(self):
        self.replay("unknown_chatter")

    def test_partial_during_hold_fault(self):
        self.replay("partial")

    def test_correlated_duplicate_during_hold_fault(self):
        self.replay("duplicate")

    def test_crc_during_hold_fault(self):
        self.replay("crc")

    def test_state_event_does_not_enter_extended_hold(self):
        self.replay("fault_state")

    def test_multilane_state_conflict_does_not_enter_extended_hold(self):
        self.replay("multilane")


class MutationContractTests(unittest.TestCase):
    def test_uncertain_mutation_never_returns_retryable_timeout(self):
        from client.k2_hardware_bus import decode
        def wire(f,addr,fn):
            if fn==0x0e: f.send(frame(addr,fn,b""))
            elif fn!=0x11: self.fail("unexpected command")
        with Fixture(wire,"--emulator-protocol",allow_loss=True,model="plus") as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(2)
                sock.connect(f.socket)
                seq=0
                def call(kind,payload):
                    nonlocal seq
                    seq+=1
                    sock.sendall(encode(kind,seq,payload))
                    ident,status,data=decode(sock.recv(2048))
                    self.assertEqual(ident,seq)
                    return status,data
                status,data=call(1,b"K")
                self.assertEqual(status,OK)
                _,gen=struct.unpack_from("<QQ",data)
                self.assertEqual(call(9,struct.pack("<QQIQQQQQ",gen,1,(1<<4)|(1<<6),1,1,1,1,1))[0],OK)
                probe=bytes([0x81,4,0,0x0e,2])
                self.assertEqual(call(6,struct.pack("<QQIBBB",0,1,100,1,0,0)+bytes(14)+probe)[0],OK)
                self.assertEqual(call(9,struct.pack("<QQIQQQQQ",gen,2,(1<<6)|(1<<8)|(1<<16),1,1,1,1,1))[0],OK)
                mutation=bytes([0x81,4,0,0x11,2])
                payload=struct.pack("<QQIBBB",0,2,100,1,0,0)+bytes(14)+mutation
                self.assertEqual(call(6,payload)[0],AMBIGUOUS)
                self.assertEqual(call(6,payload)[0],AMBIGUOUS)
                self.assertEqual(f.requests,[(0x81,0x0e),(0x81,0x11)])

class BeltCapabilityTests(unittest.TestCase):
    def test_generic_emulator_clean_generation_rebinds_like_normal_mode(self):
        from client.native_test_abi import _decode
        with Fixture(lambda *_:self.fail("unexpected wire"),"--emulator-protocol",
                     allow_loss=True) as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as old:
                old.settimeout(2);old.connect(f.socket)
                old.sendall(encode(1,1,b"K\x0f\x03"))
                packet=_decode(old.recv(2048))
                self.assertEqual(packet[:3],(128,1,OK))
                _,gen=struct.unpack_from("<QQ",packet[3])
                old.sendall(encode(9,2,struct.pack("<QQIQQQQQ",gen,1,65,1,1,1,1,1)))
                self.assertEqual(_decode(old.recv(2048))[:3],(128,2,OK))
                old.sendall(encode(12,3,struct.pack("<QQ",gen,1)))
                self.assertEqual(_decode(old.recv(2048))[:3],(128,3,OK))
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as new:
                    new.settimeout(2);new.connect(f.socket)
                    new.sendall(encode(1,1,b"K\x03\x00"))
                    packet=_decode(new.recv(2048))
                    self.assertEqual(packet[:3],(128,1,OK))
                    self.assertEqual(packet[3][-4:],b"\x00\x00\x03\x00")
                    self.assertNotEqual(struct.unpack_from("<QQ",packet[3])[1],gen)
                    self.assertFalse(f.requests)

    def test_actual_configured_capability_claim_matches_explicit_fixture(self):
        from client.native_test_abi import _decode
        with Fixture(lambda *_:self.fail("unexpected wire"),"--emulator-protocol",
                     allow_loss=True,model="pro") as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(2);sock.connect(f.socket)
                sock.sendall(encode(1,1,b"K\x0f\x03"))
                self.assertEqual(_decode(sock.recv(2048))[:3],(128,1,INVALID))
                sock.sendall(encode(1,2,b"K\x03\x00"))
                packet=_decode(sock.recv(2048))
                self.assertEqual(packet[:3],(128,2,OK))
                self.assertEqual(packet[3][-2:],b"\x03\x00")
                self.assertFalse(f.requests)

    def replay(self,model):
        from client.k2_hardware_bus import decode
        def wire(f,addr,fn):
            self.assertEqual(addr,0x21)
            f.send(frame(addr,fn,bytes(4) if fn==0 else bytes(13)))
        with Fixture(wire,"--emulator-protocol",allow_loss=True,model=model) as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(2)
                sock.connect(f.socket)
                seq=0
                def call(kind,payload):
                    nonlocal seq
                    seq+=1
                    sock.sendall(encode(kind,seq,payload))
                    ident,status,data=decode(sock.recv(2048))
                    self.assertEqual(ident,seq)
                    return status,data
                _,data=call(1,b"K")
                _,gen=struct.unpack_from("<QQ",data)
                flags=(1<<0)|(1<<6)|(1<<8)|(1<<16)
                self.assertEqual(call(9,struct.pack("<QQIQQQQQ",gen,1,flags,1,1,1,1,1))[0],OK)
                def request(body):
                    return call(6,struct.pack("<QQIBBB",0,1,100,1,0,0)+bytes(14)+body)[0]
                # Exact flash record write is unavailable until this belt's
                # real matched version response establishes capability.
                mutation=bytes([0x21,16,0,4,3])+bytes(12)
                self.assertEqual(request(mutation),INVALID)
                read=request(bytes([0x21,3,0,0]))
                if model!="plus":
                    self.assertEqual(read,INVALID)
                    self.assertFalse(f.requests)
                else:
                    self.assertEqual(read,OK)
                    self.assertEqual(request(mutation),OK)
                    self.assertEqual(f.requests,[(0x21,0),(0x21,4)])

    def test_plus_belt_verified_write_only(self):
        self.replay("plus")

    def test_pro_belt_not_supported(self):
        self.replay("pro")

    def test_base_belt_not_supported(self):
        self.replay("base")


class CfsMotionUncertaintyTests(unittest.TestCase):
    def test_admitted_stage4_timeout_faults_but_explicit_device_error_does_not(self):
        from client.native_test_abi import _decode, FAULT_EVENT, FAULT
        def scenario(f,addr,fn):
            if fn==0xa2: f.send(identity(addr,fn,7))
            elif fn==0x0d: f.send(frame(addr,fn,b""))
            elif fn==0x08: f.send(frame(addr,fn,b"\x01"))
            elif fn==0x10 and sum(code==0x10 for _,code in f.requests)==1:
                f.send(frame(addr,fn,b"",status=1))
            # second stage4 and standby BUFFER read deliberately no response.
        with Fixture(scenario,"--emulator-protocol",allow_loss=True,model="plus") as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(2);sock.connect(f.socket)
                def call(id,kind,payload):
                    sock.sendall(encode(kind,id,payload))
                    return _decode(sock.recv(2048))
                data=call(1,1,b"K")[3]
                _,gen=struct.unpack_from("<QQ",data)
                self.assertEqual(call(2,9,struct.pack("<QQIQQQQQ",gen,1,65,1,1,1,1,1))[2],OK)
                sock.sendall(encode(11,3,struct.pack("<QBBB",1,1,1,0)+bytes(52)))
                while True:
                    kind,ident,status,data=_decode(sock.recv(2048))
                    if kind==128: break
                    self.assertEqual(kind,129)
                self.assertEqual((ident,status,data[0]),(3,OK,4))
                # A standby read timeout must remain a typed read result,
                # not a motion uncertainty fault.
                body=bytes([1,3,0xff,0x05])
                self.assertEqual(call(4,6,struct.pack("<QQIBBB",0,1,50,1,0,0)+bytes(14)+body)[2],3)
                self.assertEqual(call(5,9,struct.pack("<QQIQQQQQ",gen,2,72,1,1,2,2,1))[2],OK)
                session=struct.pack("<QQQB",17,2,gen,0)
                self.assertEqual(call(6,7,session)[2],OK)
                scope=struct.pack("<B12sB",1,bytes([7])+bytes(11),1)
                stage4=bytes([1,6,0xff,0x10,1,4,0])
                stage6=bytes([1,6,0xff,0x10,1,6,0])
                payload=lambda body: struct.pack("<QQIBBB",17,2,50,1,0,0)+scope+body
                explicit=call(7,6,payload(stage4))
                self.assertEqual(explicit[:3],(128,7,OK))
                self.assertEqual(explicit[3][3],1)
                sock.sendall(encode(6,8,payload(stage4)))
                # queued attempted cleanup must not reach UART after
                # uncertain admitted motion. A genuine stop route is
                # a separate physical qualification requirement.
                sock.sendall(encode(6,9,payload(stage6)))
                fault=_decode(sock.recv(2048))
                self.assertEqual((fault[0],fault[2],fault[3][-1]),(FAULT_EVENT,FAULT,9))
                self.assertEqual(sum(code==0x10 for _,code in f.requests),2)


class DriverReadinessTests(unittest.TestCase):
    def replay(self, scenario):
        from client.native_test_abi import _decode, NOT_READY, TIMEOUT
        queries=[]
        with tempfile.TemporaryDirectory() as d:
            policy=Path(d)/"readiness.conf"
            policy.write_text("version=1\nmotor_xy_driver_ready_ms=200\ncfs_topology_ready_ms=60000\n")
            policy.chmod(0o644)
            def wire(f,addr,fn):
                if fn==0x0e:
                    if addr==0x81:f.send(frame(addr,fn,b""))
                    return
                self.assertEqual((addr,fn),(0x81,5))
                queries.append(1)
                if scenario=="timeout":return
                if scenario=="malformed":f.send(frame(addr,fn,b"\x00\x02\x01"));return
                if scenario=="duplicate":
                    reply=frame(addr,fn,b"\x00\x00\x00")
                    f.send(reply+reply);return
                state=b"\x00\x01\x01" if scenario=="early" and len(queries)==2 else b"\x00\x00\x00"
                f.send(frame(addr,fn,state))
            with Fixture(wire,"--emulator-protocol",allow_loss=True,model="plus",readiness_policy=policy) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                    sock.settimeout(2);sock.connect(f.socket)
                    seq=0
                    def rpc(kind,payload):
                        nonlocal seq
                        seq+=1;sock.sendall(encode(kind,seq,payload))
                        result=_decode(sock.recv(2048));self.assertEqual(result[1],seq)
                        return result[2],result[3]
                    _,data=rpc(1,b"K");_,gen=struct.unpack_from("<QQ",data)
                    def ctx(rev,flags,epoch=1):
                        return rpc(9,struct.pack("<QQIQQQQQ",gen,rev,flags,1,1,epoch,epoch,1))
                    def request(rev,body,flag=0,attempts=1):
                        return rpc(6,struct.pack("<QQIBBB",0,rev,50 if body[0]==0xff else 100,attempts,flag,0)+bytes(14)+body)
                    self.assertEqual(ctx(1,1|16|32)[0],OK)
                    self.assertEqual(request(1,bytes([0x81,4,0,0x0e,2]))[0],OK)
                    self.assertEqual(ctx(2,1|16|64)[0],OK)
                    body=bytes([0x81,4,0,5,4])
                    self.assertEqual(request(2,body,32,2)[0],INVALID)
                    self.assertEqual(request(2,bytes([0x83,4,0,5,4]),32)[0],INVALID)
                    started=time.monotonic()
                    status,data=request(2,body,32)
                    elapsed=time.monotonic()-started
                    if scenario=="early":
                        self.assertEqual(status,OK);self.assertEqual(len(queries),2)
                        self.assertEqual(data,frame(0x81,5,b"\x00\x01\x01"))
                        self.assertLess(elapsed,.19)
                    elif scenario=="pending":
                        self.assertEqual(status,NOT_READY);self.assertGreater(len(queries),1)
                        self.assertLess(elapsed,.35)
                    else:
                        self.assertEqual(status,TIMEOUT if scenario=="timeout" else AMBIGUOUS)
                        self.assertEqual(len(queries),1)
                        self.assertEqual(request(2,body,32)[0],FENCED)
                        # A new broad wake cannot bypass a fenced motor observation.
                        self.assertEqual(ctx(3,1|16|32)[0],OK)
                        self.assertEqual(request(3,bytes([0xff,4,0,0x0e,1]))[0],AMBIGUOUS)
                        self.assertNotIn((0xff,0x0e),f.requests)
    def test_readiness_early(self):self.replay("early")
    def test_readiness_pending_cutoff(self):self.replay("pending")
    def test_readiness_missing_no_replay(self):self.replay("timeout")
    def test_readiness_malformed_no_replay(self):self.replay("malformed")
    def test_readiness_duplicate_no_replay(self):self.replay("duplicate")


    def test_same_flags_replaced_operation_cannot_continue(self):
        from client.native_test_abi import _decode
        received,release=threading.Event(),threading.Event()
        def wire(f,addr,fn):
            if fn==0x0e:f.send(frame(addr,fn,b""));return
            received.set()
            self.assertTrue(release.wait(1))
            f.send(frame(addr,fn,b"\x00\x00\x00"))
        with Fixture(wire,"--emulator-protocol",allow_loss=True,model="plus") as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(2);sock.connect(f.socket)
                def submit(ident,kind,data):sock.sendall(encode(kind,ident,data))
                def rpc(ident,kind,data):submit(ident,kind,data);return _decode(sock.recv(2048))
                _,_,_,data=rpc(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                def ctx(rev,flags,epoch):return struct.pack("<QQIQQQQQ",gen,rev,flags,1,1,epoch,epoch,1)
                self.assertEqual(rpc(2,9,ctx(1,1|16|32,1))[2],OK)
                probe=struct.pack("<QQIBBB",0,1,100,1,0,0)+bytes(14)+bytes([0x81,4,0,0x0e,2])
                self.assertEqual(rpc(3,6,probe)[2],OK)
                self.assertEqual(rpc(4,9,ctx(2,1|16|64,1))[2],OK)
                body=struct.pack("<QQIBBB",0,2,300,1,32,0)+bytes(14)+bytes([0x81,4,0,5,4])
                submit(5,6,body)
                self.assertTrue(received.wait(1))
                self.assertEqual(rpc(6,9,ctx(3,1|16|64,2))[2],OK)
                release.set()
                self.assertEqual(_decode(sock.recv(2048))[:3],(128,5,AMBIGUOUS))
                self.assertEqual(f.requests.count((0x81,5)),1)


class CfsTopologyCutoffTests(unittest.TestCase):
    def test_cutoff_before_any_eligible_tx(self):
        from client.native_test_abi import _decode
        with tempfile.TemporaryDirectory() as d:
            policy=Path(d)/"readiness.conf"
            policy.write_text("version=1\nmotor_xy_driver_ready_ms=1000\ncfs_topology_ready_ms=30\n")
            policy.chmod(0o644)
            with Fixture(lambda *_:self.fail("unexpected wire"),"--emulator-protocol",allow_loss=True,model="plus",readiness_policy=policy) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                    sock.settimeout(2);sock.connect(f.socket)
                    sock.sendall(encode(1,1,b"K"));_,_,_,data=_decode(sock.recv(2048))
                    _,gen=struct.unpack_from("<QQ",data)
                    sock.sendall(encode(9,2,struct.pack("<QQIQQQQQ",gen,1,1,1,1,1,1,1)))
                    self.assertEqual(_decode(sock.recv(2048))[2],OK)
                    sock.sendall(encode(7,3,struct.pack("<QQQB",17,1,gen,0)))
                    self.assertEqual(_decode(sock.recv(2048))[2],OK)
                    sock.sendall(encode(11,4,struct.pack("<QBBB",1,1,1,0)+bytes(52)))
                    progress=_decode(sock.recv(2048))
                    self.assertEqual(progress[:3],(129,4,OK))
                    terminal=_decode(sock.recv(2048))
                    self.assertEqual(terminal[:3],(128,4,OK))
                    self.assertEqual(terminal[3][0],9)
                    self.assertFalse(f.requests)


    def test_admitted_observation_closes_after_cutoff_without_new_work(self):
        from client.native_test_abi import _decode
        with tempfile.TemporaryDirectory() as d:
            policy=Path(d)/"readiness.conf"
            policy.write_text("version=1\nmotor_xy_driver_ready_ms=1000\ncfs_topology_ready_ms=30\n")
            policy.chmod(0o644)
            wire_received,release=threading.Event(),threading.Event()
            def wire(f,addr,fn):
                self.assertEqual((addr,fn),(1,0xa2))
                wire_received.set()
                self.assertTrue(release.wait(1))
                f.send(identity(addr,fn,7))
            with Fixture(wire,"--emulator-protocol",allow_loss=True,model="plus",readiness_policy=policy) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                    sock.settimeout(2);sock.connect(f.socket)
                    sock.sendall(encode(1,1,b"K"));_,_,_,data=_decode(sock.recv(2048))
                    _,gen=struct.unpack_from("<QQ",data)
                    sock.sendall(encode(9,2,struct.pack("<QQIQQQQQ",gen,1,65,1,1,1,1,1)))
                    self.assertEqual(_decode(sock.recv(2048))[2],OK)
                    sock.sendall(encode(11,3,struct.pack("<QBBB",1,1,1,0)+bytes(52)))
                    self.assertEqual(_decode(sock.recv(2048))[:3],(129,3,OK))
                    self.assertTrue(wire_received.wait(1))
                    # Wait past the configured cutoff; no premature terminal.
                    self.assertFalse(select.select([sock],[],[],.05)[0])
                    release.set()
                    terminal=_decode(sock.recv(2048))
                    self.assertEqual(terminal[:3],(128,3,OK))
                    self.assertEqual(terminal[3][0],9)
                    self.assertEqual(terminal[3][17],0)
                    self.assertEqual(f.requests,[(1,0xa2)])


    def test_last_presence_reply_after_cutoff_cannot_publish_ready_map(self):
        from client.native_test_abi import _decode
        with tempfile.TemporaryDirectory() as d:
            policy=Path(d)/"readiness.conf"
            policy.write_text("version=1\nmotor_xy_driver_ready_ms=1000\ncfs_topology_ready_ms=200\n")
            policy.chmod(0o644)
            final_read,release=threading.Event(),threading.Event()
            def wire(f,addr,fn):
                self.assertEqual(addr,1)
                if fn==0xa2:f.send(identity(addr,fn,7))
                elif fn==0x0d:f.send(frame(addr,fn,b""))
                elif fn==0x08:
                    final_read.set()
                    self.assertTrue(release.wait(1))
                    f.send(frame(addr,fn,b"\x01"))
                else:self.fail("new work after cutoff")
            with Fixture(wire,"--emulator-protocol",allow_loss=True,model="plus",readiness_policy=policy) as f:
                with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                    sock.settimeout(2);sock.connect(f.socket)
                    sock.sendall(encode(1,1,b"K"));_,_,_,data=_decode(sock.recv(2048))
                    _,gen=struct.unpack_from("<QQ",data)
                    sock.sendall(encode(9,2,struct.pack("<QQIQQQQQ",gen,1,65,1,1,1,1,1)))
                    self.assertEqual(_decode(sock.recv(2048))[2],OK)
                    sock.sendall(encode(11,3,struct.pack("<QBBB",1,1,1,0)+bytes(52)))
                    self.assertEqual(_decode(sock.recv(2048))[:3],(129,3,OK))
                    self.assertTrue(final_read.wait(1))
                    time.sleep(.22)  # test injects late final valid reply after policy cutoff
                    release.set()
                    last_mask=None
                    while True:
                        packet=_decode(sock.recv(2048))
                        if packet[0]==128:break
                        last_mask=packet[3][32]
                    self.assertEqual(packet[:3],(128,3,OK))
                    self.assertEqual(packet[3][0],9)
                    self.assertEqual(packet[3][17],0)
                    self.assertEqual(last_mask,0)
                    self.assertEqual(f.requests,[(1,0xa2),(1,0x0d),(1,0x08)])


class ProtectionEventLeaseTests(unittest.TestCase):
    def replay(self, case, log_file=None):
        from client.native_test_abi import _decode, LEASE_CONFLICT
        gate,owned=threading.Event(),threading.Event()
        def scenario(f,addr,fn):
            if fn==0x0e and addr==0x81:f.send(frame(addr,fn,b""))
            elif fn==0xa2:f.send(identity(addr,fn,7))
            elif fn==0x0d:f.send(frame(addr,fn,b""))
            elif fn==0x08:f.send(frame(addr,fn,b"\x01"))
            elif fn in (0x04,0x11):
                owned.set()
                if gate.wait(2):f.send(frame(addr,fn,b""))
            elif fn==0x0c:f.send(frame(addr,fn,bytes(8)))
            else:self.fail("unexpected wire command")
        with Fixture(scenario,"--emulator-protocol",allow_loss=True,model="plus",log_file=log_file,
                     diagnostic_trace=False if log_file else None) as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(3);sock.connect(f.socket)
                def submit(id,kind,payload):sock.sendall(encode(kind,id,payload))
                def call(id,kind,payload):
                    submit(id,kind,payload);return _decode(sock.recv(2048))
                _,_,_,data=call(1,1,b"K");_,gen=struct.unpack_from("<QQ",data)
                def context(rev,flags,op=1):
                    return struct.pack("<QQIQQQQQ",gen,rev,flags,1,1,op,op,1)
                self.assertEqual(call(2,9,context(1,80))[2],OK)
                probe=struct.pack("<QQIBBB",0,1,100,1,0,0)+bytes(14)+bytes([0x81,4,0,0x0e,2])
                self.assertEqual(call(3,6,probe)[2],OK)
                self.assertEqual(call(4,9,context(2,65|(1<<16)))[2],OK)
                submit(5,11,struct.pack("<QBBB",2,1,1,0)+bytes(52))
                while True:
                    packet=_decode(sock.recv(2048))
                    if packet[0]==128:break
                    self.assertEqual(packet[0],129)
                self.assertEqual((packet[1],packet[2],packet[3][0]),(5,OK,4))
                self.assertEqual(call(6,9,context(3,72|(1<<16),2))[2],OK)
                sess=struct.pack("<QQQB",17,3,gen,0)
                self.assertEqual(call(7,7,sess)[2],OK)
                scope=struct.pack("<B12sB",1,bytes([7])+bytes(11),1)
                body=bytes([1,5,0xff,0x04,1,0] if case=="short" else
                           [1,5,0xff,0x11,1,1])
                path=struct.pack("<QQIBBB",17,3,1000,1,0,0)+scope+body
                event=struct.pack("<QQIBBB",0,3,250,1,16,0)+bytes(14)+bytes([0x81,4,0,0x0c,11])
                # Reject an attempted CFS event flag and event retry budget.
                bad=struct.pack("<QQIBBB",0,3,250,2,16,0)+bytes(14)+event[-5:]
                self.assertEqual(call(8,6,bad)[2],INVALID)
                self.assertEqual(call(9,6,event[:-5]+bytes([1,4,0xff,0x08,0]))[2],INVALID)
                if case=="session_only":
                    submit(10,6,event)
                    self.assertFalse(select.select([sock],[],[],.01)[0])
                    self.assertNotIn((0x81,0x0c),f.requests)
                    self.assertEqual(call(12,8,sess)[2],OK)
                    self.assertEqual(_decode(sock.recv(2048))[:3],(128,10,OK))
                    return
                if case=="queued":
                    submit(10,6,event)
                    submit(11,6,path)
                    event_id,path_id=10,11
                else:
                    submit(10,6,path)
                    self.assertTrue(owned.wait(1))
                    submit(11,6,event)
                    event_id,path_id=11,10
                try:
                    self.assertTrue(owned.wait(1))
                    if case=="disconnect":
                        sock.close()
                        self.assertNotEqual(f.proc.wait(timeout=2),0)
                        self.assertNotIn((0x81,0x0c),f.requests)
                        return
                    if case!="short":
                        self.assertEqual(_decode(sock.recv(2048)),(128,event_id,LEASE_CONFLICT,b""))
                        self.assertNotIn((0x81,0x0c),f.requests)
                        # No preemption, replay, fault, or synthetic terminal
                        # reply to the actual CFS physical operation.
                        self.assertFalse(select.select([sock],[],[],.01)[0])
                    else:
                        self.assertFalse(select.select([sock],[],[],.01)[0])
                finally:gate.set()
                self.assertEqual(_decode(sock.recv(2048))[:3],(128,path_id,OK))
                self.assertEqual(call(12,8,sess)[2],OK)
                if case=="short":
                    self.assertEqual(_decode(sock.recv(2048))[:3],(128,event_id,OK))
                else:
                    # Denial was before TX, so no identity fence was created.
                    self.assertEqual(call(13,6,event)[2],OK)
                self.assertEqual(f.requests.count((0x81,0x0c)),1)
                self.assertEqual(sum(fn in (0x04,0x11) for _,fn in f.requests),1)

    def test_active_extended_lease_refuses_event_before_transmission(self):
        self.replay("active")

    def test_default_conflict_attribution_is_bound_to_active_owner(self):
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/"k2-hardware-bus.log"
            self.replay("active",path)
            lines=path.read_text().splitlines()
            line=next(x for x in lines if "event=event_verification_conflict" in x)
            fields=dict(item.split("=",1) for item in line.split()[1:])
            expected={"job":"11","address":"129","fn":"12","status":"10","no_tx":"1",
                      "blocker_job":"10","blocker_address":"1","blocker_fn":"17",
                      "blocker_stage":"1","blocker_session":"17","blocker_reply":"0"}
            for key,value in expected.items():self.assertEqual(fields[key],value,key)
            self.assertEqual(fields["gen"],fields["blocker_gen"])
            self.assertGreater(int(fields["blocker_deadline_ns"]),0)
            self.assertGreaterEqual(int(fields["blocker_elapsed_us"]),0)
            self.assertIn("event_conflicts=1",lines[-1])
            self.assertFalse(any("event=lease_admit" in x for x in lines))

    def test_extended_lease_starts_while_event_is_queued(self):
        self.replay("queued")

    def test_short_lease_and_pending_session_still_use_normal_arbitration(self):
        self.replay("short")

    def test_session_alone_is_not_extended_lease_conflict(self):
        self.replay("session_only")

    def test_lost_klippy_owner_during_event_never_transmits_motor_read(self):
        self.replay("disconnect")


class ScopedReclaimFenceTests(unittest.TestCase):
    def test_same_address_uid_does_not_unfence_but_actual_modeled_reassignment_does(self):
        from client.native_test_abi import _decode
        active=True
        state_timeout=True
        wrong_identity=False
        def wire(f,addr,fn):
            nonlocal active
            if fn==0xa2 and addr==1 and active:
                valid=identity(1,fn,8 if wrong_identity else 7)
                if wrong_identity:f.send(valid[:-1]+bytes([valid[-1]^1]))
                f.send(valid)
            elif fn==0xa1 and not active:
                f.send(identity(0xfe,fn,7))
            elif fn==0xa0 and not active:
                f.send(identity(1,fn,7))
                active=True
            elif fn==0x0d:f.send(frame(addr,fn,b""))
            elif fn==0x08:f.send(frame(addr,fn,b"\x01"))
            elif fn==0x0a and not state_timeout:f.send(frame(addr,fn,bytes([25,34,0,0,0,0])))
        with Fixture(wire,"--emulator-protocol",allow_loss=True,model="plus") as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(10);sock.connect(f.socket)
                seq=0
                def call(kind,payload):
                    nonlocal seq
                    seq+=1;sock.sendall(encode(kind,seq,payload))
                    while True:
                        kind_,ident,status,data=_decode(sock.recv(2048))
                        self.assertEqual(ident,seq)
                        if kind_==128:return status,data
                        self.assertEqual(kind_,129)
                _,data=call(1,b"K");_,gen=struct.unpack_from("<QQ",data)
                flags=65|(1<<11)
                self.assertEqual(call(9,struct.pack("<QQIQQQQQ",gen,1,flags,1,1,1,1,1))[0],OK)
                _,snapshot=call(11,struct.pack("<QBBB",1,1,1,0)+bytes(52))
                self.assertEqual(snapshot[0],4)
                req=struct.pack("<QQIBBB",0,1,100,1,0,0)+bytes(14)+bytes([1,3,0xff,0x0a])
                self.assertEqual(call(6,req)[0],3)
                self.assertEqual(call(6,req)[0],FENCED)
                retained=struct.pack("<Q",1)+bytes([1,7])+bytes(11)+bytes(39)
                self.assertEqual(call(13,retained),(OK,b"\x00"))
                self.assertEqual(call(6,req)[0],FENCED)
                self.assertFalse(any(fn==0xa0 for _,fn in f.requests))
                active=False;state_timeout=False
                self.assertEqual(call(13,retained),(OK,b"\x01"))
                self.assertIn((0xfe,0xa0),f.requests)
                self.assertEqual(call(6,req)[0],OK)
                wrong_identity=True
                query=struct.pack("<QQIBBB",0,1,500,1,0,0)+bytes(14)+bytes([1,3,0,0xa2])
                self.assertEqual(call(6,query)[0],AMBIGUOUS)
                self.assertEqual(call(6,query)[0],FENCED)


class OwnerHandoffTests(unittest.TestCase):
    def test_unproven_disconnect_is_terminal_even_after_idle_context(self):
        from client.native_test_abi import _decode

        for flags in (65, 2 | 64):
            with self.subTest(flags=flags):
                with Fixture(lambda *args: None, "--emulator-protocol",
                             allow_loss=True, model="plus") as f:
                    with socket.socket(socket.AF_UNIX,
                                       socket.SOCK_SEQPACKET) as owner:
                        owner.settimeout(2)
                        owner.connect(f.socket)
                        owner.sendall(encode(1, 1, b"K"))
                        _, _, result, data = _decode(owner.recv(2048))
                        self.assertEqual(result, OK)
                        _, gen = struct.unpack_from("<QQ", data)
                        owner.sendall(encode(9, 2, struct.pack("<QQIQQQQQ",
                            gen, 1, flags, 1, 1, 1, 1, 1)))
                        self.assertEqual(_decode(owner.recv(2048))[:3],
                                         (128, 2, OK))
                    self.assertNotEqual(f.proc.wait(timeout=2), 0)
                    self.assertEqual(f.requests, [])

    def test_fresh_owner_cannot_reclaim_predecessor_topology(self):
        from client.native_test_abi import _decode

        def wire(f, addr, fn):
            if fn == 0xa2 and addr == 1:
                f.send(identity(1, fn, 7))
            elif fn == 0x0d:
                f.send(frame(addr, fn, b""))
            elif fn == 0x08:
                f.send(frame(addr, fn, b"\x01"))
            elif fn == 0x0a:
                f.send(frame(addr, fn, bytes([25, 34, 0, 0, 0, 0])))

        def call(sock, kind, seq, payload):
            sock.sendall(encode(kind, seq, payload))
            while True:
                response, ident, status, data = _decode(sock.recv(2048))
                self.assertEqual(ident, seq)
                if response == 128:
                    return status, data
                self.assertEqual(response, 129)

        with Fixture(wire, "--emulator-protocol", allow_loss=True,
                     model="plus") as f:
            flags = 65 | (1 << 11)
            with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as old:
                old.settimeout(10)
                old.connect(f.socket)
                status, data = call(old, 1, 1, b"K")
                self.assertEqual(status, OK)
                epoch, generation = struct.unpack_from("<QQ", data)
                context = struct.pack("<QQIQQQQQ", generation, 1, flags,
                                      1, 1, 1, 1, 1)
                self.assertEqual(call(old, 9, 2, context)[0], OK)
                status, snapshot = call(old, 11, 3,
                    struct.pack("<QBBB", 1, 1, 1, 0)+bytes(52))
                self.assertEqual((status, snapshot[0], snapshot[17]),
                                 (OK, 4, 1))
                self.assertEqual(call(old, 12, 4,
                    struct.pack("<QQ", generation, 1)), (OK, b""))

            with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as new:
                new.settimeout(10)
                new.connect(f.socket)
                status, data = call(new, 1, 1, b"K")
                self.assertEqual(status, OK)
                new_epoch, new_generation = struct.unpack_from("<QQ", data)
                self.assertEqual(new_epoch, epoch)
                self.assertNotEqual(new_generation, generation)
                self.assertEqual(data[24:26], bytes(2))
                context = struct.pack("<QQIQQQQQ", new_generation, 1,
                                      flags, 1, 1, 1, 1, 1)
                self.assertEqual(call(new, 9, 2, context)[0], OK)
                before = len(f.requests)
                # This fresh principal must not use the released owner's
                # retained CFS identity to authorize a runtime reclaim.
                retained = struct.pack("<Q", 1)+bytes([1, 7])+bytes(50)
                self.assertEqual(call(new, 13, 3, retained), (INVALID, b""))
                self.assertEqual(len(f.requests), before)
                status, snapshot = call(new, 11, 4,
                    struct.pack("<QBBB", 1, 1, 1, 0)+bytes(52))
                self.assertEqual((status, snapshot[0], snapshot[17]),
                                 (OK, 4, 1))
                self.assertEqual(call(new, 12, 5,
                    struct.pack("<QQ", new_generation, 1)), (OK, b""))
                self.assertIsNone(f.proc.poll())


class AssignmentClosureTests(unittest.TestCase):
    def test_assignment_completed_while_motor_queue_nonidle(self):
        self._assignment_epoch_rollover(False)

    def test_assignment_genuine_path_revocation_faults(self):
        self._assignment_epoch_rollover(True)

    def _assignment_epoch_rollover(self,revoke):
        from client.native_test_abi import _decode, FAULT_EVENT, FAULT
        assigned=threading.Event()
        verified=threading.Event()
        def scenario(f,addr,fn):
            if fn==0xa1:
                f.send(identity(0xfe,fn,7))
            elif fn==0xa0:
                f.send(identity(1,fn,7)*3)
                assigned.set()
            elif fn==0xa2 and assigned.is_set():
                f.send(identity(addr,fn,7))
                verified.set()
            elif fn==0x0d: f.send(frame(addr,fn,b""))
            elif fn==0x08: f.send(frame(addr,fn,b"\x01"))
        with Fixture(scenario,"--emulator-protocol",allow_loss=True,model="plus") as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(6);sock.connect(f.socket)
                sock.sendall(encode(1,1,b"K"))
                _,_,status,data=_decode(sock.recv(2048));self.assertEqual(status,OK)
                _,gen=struct.unpack_from("<QQ",data)
                def ctx(id,rev,flags,path=1):
                    sock.sendall(encode(9,id,struct.pack("<QQIQQQQQ",gen,rev,flags,1,1,1,path,1)))
                    self.assertEqual(_decode(sock.recv(2048))[:3],(128,id,OK))
                ctx(2,1,65)
                sock.sendall(encode(11,3,struct.pack("<QBBB",1,1,1,0)+bytes(52)))
                self.assertEqual(_decode(sock.recv(2048))[0],129)
                self.assertTrue(assigned.wait(5))
                # Ordinary motor buffer occupancy removes IDLE after
                # A0 already transmitted, not a path/identity revoke.
                ctx(4,2,64,2 if revoke else 1)
                if revoke:
                    event=_decode(sock.recv(2048))
                    self.assertEqual((event[0],event[2],event[3][-1]),(FAULT_EVENT,FAULT,10))
                    self.assertFalse(verified.is_set())
                    self.assertEqual(f.requests[-1],(0xfe,0xa0))
                    self.assertEqual(sum(fn==0xa0 for _,fn in f.requests),1)
                    return
                if not verified.wait(2):
                    self.fail("A2 not transmitted after closed A0: %r" % (_decode(sock.recv(2048)),))
                progress=_decode(sock.recv(2048))
                self.assertEqual(progress[0],129)
                self.assertEqual(progress[3][32],1)
                self.assertNotIn((1,0x0d),f.requests)
                self.assertFalse(select.select([sock],[],[],.05)[0])
                ctx(5,3,65)
                result=_decode(sock.recv(2048))
                self.assertEqual(result[:3],(128,3,OK))
                self.assertEqual(result[3][0],4)
                self.assertEqual(f.requests[-3:],[(1,0xa2),(1,0x0d),(1,0x08)])
                self.assertEqual(sum(fn==0xa0 for _,fn in f.requests),1)

    def test_corrupt_assignment_continuation_after_collection(self):
        from client.native_test_abi import _decode, FAULT_EVENT, FAULT
        def scenario(f,addr,fn):
            if fn==0xa2: return
            if fn==0xa1:
                f.send(identity(0xfe,0xa1,7))
                return
            self.assertEqual(fn,0xa0)
            valid=identity(1,0xa0,7)
            f.send(valid)
            until=time.monotonic()+1
            # Keep one legitimate duplicate near the end of the 500ms
            # collection, so WIRE_CLOSING is a real quiet interval.
            while time.monotonic()<until:
                lines=os.pread(f.log.fileno(),32768,0).splitlines()
                closed=[row for row in lines if b"event=tx_closed " in row and b"fn=160 " in row]
                if closed:
                    tx_ns=int(closed[-1].split(b"mono_ns=")[1].split()[0])
                    time.sleep(max(0,(tx_ns+497_000_000-time.monotonic_ns())/1e9))
                    f.send(valid)
                    break
                time.sleep(.0005)
            else: self.fail("A0 TX closure not observed")
            while time.monotonic()<until:
                lines=os.pread(f.log.fileno(),32768,0).splitlines()
                if any(b"event=wire_closing " in row and b"fn=160 " in row for row in lines):
                    break
                time.sleep(.0005)
            else:
                self.fail("actual A0 closing trace not observed")
            f.send(valid[:-1]+bytes([valid[-1]^1]))
        with Fixture(scenario,"--emulator-protocol",allow_loss=True,model="plus") as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(6)
                sock.connect(f.socket)
                sock.sendall(encode(1,1,b"K"))
                _,_,status,data=_decode(sock.recv(2048));self.assertEqual(status,OK)
                _,gen=struct.unpack_from("<QQ",data)
                sock.sendall(encode(9,2,struct.pack("<QQIQQQQQ",gen,1,65,1,1,1,1,1)))
                self.assertEqual(_decode(sock.recv(2048))[2],OK)
                sock.sendall(encode(11,3,struct.pack("<QBBB",1,1,1,0)+bytes(52)))
                while True:
                    kind,ident,status,data=_decode(sock.recv(2048))
                    if kind==FAULT_EVENT: break
                    self.assertEqual(kind,129)
                self.assertEqual(status,FAULT)
                self.assertEqual(data[-1],4)
                self.assertEqual(f.requests[-1],(0xfe,0xa0),os.pread(f.log.fileno(),32768,0).decode())
                self.assertEqual(sum(fn==0xa0 for _,fn in f.requests),1)


class BaseProvisionalTests(unittest.TestCase):
    def test_read_only_cfs_and_no_inferred_motor_or_assignment(self):
        from client.k2_hardware_bus import decode
        def wire(f,addr,fn):
            self.assertEqual((addr,fn),(1,0xa2))
            f.send(identity(addr,fn,9))
        with Fixture(wire,"--emulator-protocol",allow_loss=True,model="base") as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(2)
                sock.connect(f.socket)
                seq=0
                def call(kind,payload):
                    nonlocal seq
                    seq+=1
                    sock.sendall(encode(kind,seq,payload))
                    ident,status,data=decode(sock.recv(2048))
                    self.assertEqual(ident,seq)
                    return status,data
                _,data=call(1,b"K")
                _,gen=struct.unpack_from("<QQ",data)
                self.assertEqual(call(9,struct.pack("<QQIQQQQQ",gen,1,(1<<0)|(1<<6),1,1,1,1,1))[0],OK)
                def request(body):
                    return call(6,struct.pack("<QQIBBB",0,1,500,1,0,0)+bytes(14)+body)[0]
                self.assertEqual(request(bytes([0x81,4,0,0x0e,2])),INVALID)
                self.assertEqual(call(11,struct.pack("<QBBB",1,1,1,0)+bytes(52))[0],INVALID)
                self.assertEqual(request(bytes([1,3,0,0xa2])),OK)
                self.assertEqual(f.requests,[(1,0xa2)])


class StormModelTests(unittest.TestCase):
    """Synthetic host model derived from #292, not real belt firmware."""
    def replay(self, quiet_us):
        from client.k2_hardware_bus import decode
        state={"last":None,"bytes":0,"floods":0,"short_gaps":0}
        def wire(f,addr,fn):
            now=time.monotonic()
            gap=now-state["last"] if state["last"] is not None else 1
            if gap>=.006:
                state["bytes"]=0
            else:
                state["short_gaps"]+=1
            if fn==0xa2:
                answer=identity(addr,fn,addr)
            elif fn==0x0a:
                answer=frame(addr,fn,bytes([20,40,0,0,0,0]))
            elif addr==0x82:
                answer=frame(addr,fn,bytes(8))
            else:
                answer=frame(addr,fn,bytes(4))
            state["bytes"]+=len(answer)+7
            state["last"]=time.monotonic()
            if state["bytes"]>32:
                f.send(frame(0x22,0,b"\x01")*96)
                state["floods"]+=96
            else:
                f.send(answer)

        with Fixture(wire,"--emulator-protocol",allow_loss=True,quiet_us=quiet_us) as f:
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as sock:
                sock.settimeout(3)
                sock.connect(f.socket)
                seq=0
                def call(kind,payload):
                    nonlocal seq
                    seq+=1
                    sock.sendall(encode(kind,seq,payload))
                    ident,status,data=decode(sock.recv(2048))
                    self.assertEqual(ident,seq)
                    return status,data
                status,data=call(1,b"K")
                self.assertEqual(status,OK)
                _,gen=struct.unpack_from("<QQ",data)
                self.assertEqual(call(9,struct.pack("<QQIQQQQQ",gen,1,(1<<6)|(1<<8)|(1<<16),1,1,1,1,1))[0],OK)
                def request(body):
                    return call(6,struct.pack("<QQIBBB",0,1,500,1,0,0)+bytes(14)+body)
                for addr in (1,2,3):
                    status,_=request(bytes([addr,3,0,0xa2]))
                    if status!=OK: break
                results=[]
                # Match incident's source ordering and authorized request shapes.
                for _ in range(2):
                    for addr,fn in ((0x22,0),(1,0x0a),(2,0x0a),(3,0x0a),(0x82,0x0c)):
                        body=bytes([addr,4,0,fn,11]) if addr==0x82 else bytes([addr,3,0xff if fn==0x0a else 0,fn])
                        status,reply=request(body)
                        if status==OK:
                            self.assertEqual((reply[1],reply[4]),(addr,fn))
                        results.append(status)
                return state,results

    def test_inherited_guard_avoids_modeled_flood(self):
        state,results=self.replay(8000)
        self.assertEqual(state["floods"],0)
        self.assertEqual(results,[OK]*10)

    def test_zero_guard_flood_never_becomes_false_valid_reply(self):
        state,results=self.replay(0)
        self.assertGreater(state["floods"],0)
        self.assertTrue(any(result!=OK for result in results))

if __name__ == "__main__":
    unittest.main()
