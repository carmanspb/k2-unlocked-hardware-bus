# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
#
# This file may be distributed under the terms of the GNU General Public
# License version 3 or later.
#
# Part of K2 Unlocked Hardware Bus.
# Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

"""Crash/restart ownership tests with a retained synthetic PTY remote."""
import fcntl
import os
import pty
import select
import signal
import socket
import struct
import subprocess
import tempfile
import termios
import time
import unittest
from pathlib import Path
from test_lab_daemon import BINARY, identity, frame
from client.k2_hardware_bus import encode, decode, OK, AMBIGUOUS, FENCED

class JournalRestartTests(unittest.TestCase):
    def launch(self, tty, path):
        # Keep startup diagnostics without a blocking subprocess pipe.
        startup_log=tempfile.TemporaryFile()
        self.addCleanup(startup_log.close)
        proc=subprocess.Popen([BINARY,"--emulator-protocol",tty,path,
                               "--emulator-model","plus","--synthetic-pty"],
                              stderr=startup_log)
        proc.startup_log=startup_log
        return proc

    def startup_diagnostics(self, proc):
        log=getattr(proc,"startup_log",None)
        if log is None:
            return ""
        log.seek(0)
        return log.read().decode(errors="replace")

    def connect(self, proc, path):
        sock=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET)
        sock.settimeout(2)
        for _ in range(100):
            try:
                sock.connect(path)
                return sock
            except OSError as error:
                if proc.poll() is not None:
                    sock.close()
                    self.fail(f"protocol daemon exited {proc.returncode} while connecting: "
                              f"{error}; {self.startup_diagnostics(proc)}")
                time.sleep(.01)
        sock.close()
        self.fail(f"protocol daemon not reachable: {self.startup_diagnostics(proc)}")

    def context(self, sock, flags=0):
        sock.sendall(encode(1,1,b"K"))
        ident,status,data=decode(sock.recv(2048))
        self.assertEqual((ident,status),(1,OK))
        _,gen=struct.unpack_from("<QQ",data)
        sock.sendall(encode(9,2,struct.pack("<QQIQQQQQ",gen,1,flags,1,1,1,1,1)))
        self.assertEqual(decode(sock.recv(2048))[:2],(2,OK))
        return gen

    def request(self,sock,ident,addr,fn=0xa2,payload=b"",collection=False):
        flags=4 if collection else 0
        body=bytes([addr,3+len(payload),0,fn])+payload
        sock.sendall(encode(6,ident,struct.pack("<QQIBBB",0,1,
                    2000 if collection else 500,1,flags,0)+bytes(14)+body))

    def get_wire(self,master):
        self.assertTrue(select.select([master],[],[],2)[0])
        data=os.read(master,512)
        while len(data)<3 or len(data)<data[2]+3:
            self.assertTrue(select.select([master],[],[],2)[0])
            data+=os.read(master,512)
        return data

    def kill_reset_pty(self,proc,slave):
        self.assertIsNone(proc.poll())
        proc.kill()
        self.assertEqual(proc.wait(timeout=2),-signal.SIGKILL)
        # Synthetic PTY master/slave remain open across process crash.
        # Clear only the test kernel's exclusive-open latch, not remote bytes.
        fcntl.ioctl(slave,termios.TIOCNXCL)

    def test_crashed_read_quarantines_identical_reply_across_generation(self):
        with tempfile.TemporaryDirectory() as tmp:
            path=str(Path(tmp)/"bus.sock")
            master,slave=pty.openpty()
            tty=os.ttyname(slave)
            proc=self.launch(tty,path)
            try:
                with self.connect(proc,path) as sock:
                    self.context(sock)
                    self.request(sock,3,1)
                    self.assertEqual(self.get_wire(master)[1:5],bytes([1,3,0,0xa2]))
                    self.kill_reset_pty(proc,slave)
                # Same remote and stale socket inode, no artificial reset of
                # protocol state. The old outstanding reply may still arrive.
                proc=self.launch(tty,path)
                with self.connect(proc,path) as sock:
                    gen=self.context(sock,(1<<0)|(1<<6))
                    os.write(master,identity(1,0xa2,7))
                    self.request(sock,3,1)
                    self.assertEqual(decode(sock.recv(2048))[:2],(3,FENCED))
                    self.assertFalse(select.select([master],[],[],.03)[0])
                    self.request(sock,4,2)
                    self.assertEqual(self.get_wire(master)[1:5],bytes([2,3,0,0xa2]))
                    os.write(master,identity(2,0xa2,8))
                    ident,status,data=decode(sock.recv(2048))
                    self.assertEqual((ident,status,data),(4,OK,identity(2,0xa2,8)))
                    sock.sendall(encode(12,5,struct.pack("<QQ",gen,1)))
                    self.assertEqual(decode(sock.recv(2048))[:2],(5,OK))
                proc.terminate(); self.assertEqual(proc.wait(timeout=2),0)
                fcntl.ioctl(slave,termios.TIOCNXCL)
                # Orderly handoff does not forget still-unverified old key.
                proc=self.launch(tty,path)
                with self.connect(proc,path) as sock:
                    self.context(sock)
                    self.request(sock,3,1)
                    self.assertEqual(decode(sock.recv(2048))[:2],(3,FENCED))
                    self.assertFalse(select.select([master],[],[],.03)[0])
            finally:
                if proc.poll() is None:
                    proc.terminate(); proc.wait(timeout=2)
                os.close(master); os.close(slave)

    def test_cfs_cutoff_does_not_clear_unrelated_active_read_journal(self):
        from client.native_test_abi import _decode
        with tempfile.TemporaryDirectory() as tmp:
            path=str(Path(tmp)/"bus.sock")
            policy=Path(tmp)/"readiness.conf"
            policy.write_text("version=1\nmotor_xy_driver_ready_ms=1000\ncfs_topology_ready_ms=30\n")
            policy.chmod(0o644)
            master,slave=pty.openpty()
            tty=os.ttyname(slave)
            proc=subprocess.Popen([BINARY,"--emulator-protocol",tty,path,
                                    "--emulator-model","plus","--synthetic-pty",
                                    "--readiness-policy",str(policy)],stderr=subprocess.DEVNULL)
            try:
                with self.connect(proc,path) as sock:
                    gen=self.context(sock,(1<<0)|(1<<6))
                    sock.sendall(encode(7,3,struct.pack("<QQQB",17,1,gen,0)))
                    self.assertEqual(decode(sock.recv(2048))[:2],(3,OK))
                    body=bytes([1,3,0,0xa2])
                    sock.sendall(encode(6,4,struct.pack("<QQIBBB",17,1,500,1,0,0)+bytes(14)+body))
                    self.assertEqual(self.get_wire(master)[1:5],body)
                    sock.sendall(encode(11,5,struct.pack("<QBBB",1,1,1,0)+bytes(52)))
                    self.assertEqual(_decode(sock.recv(2048))[:3],(129,5,OK))
                    expired=_decode(sock.recv(2048))
                    self.assertEqual(expired[:3],(128,5,OK))
                    self.assertEqual(expired[3][0],9)
                    # The unrelated read is still in flight. Crash before
                    # its normal closure, then preserve its ambiguity fence.
                    self.kill_reset_pty(proc,slave)
                proc=self.launch(tty,path)
                with self.connect(proc,path) as sock:
                    self.context(sock)
                    self.request(sock,3,1)
                    self.assertEqual(decode(sock.recv(2048))[:2],(3,FENCED))
                    self.assertFalse(select.select([master],[],[],.03)[0])
            finally:
                if proc.poll() is None:
                    proc.terminate();proc.wait(timeout=2)
                os.close(master);os.close(slave)

    def test_dirty_global_cannot_switch_to_read_only_alternate_endpoint(self):
        with tempfile.TemporaryDirectory() as tmp:
            path=str(Path(tmp)/"bus.sock")
            alternate=str(Path(tmp)/"alternate.sock")
            master,slave=pty.openpty()
            tty=os.ttyname(slave)
            proc=self.launch(tty,path)
            try:
                with self.connect(proc,path) as sock:
                    self.context(sock,(1<<6))
                    self.request(sock,3,0xfe,0xa1,b"\xfe\xfe",True)
                    self.assertEqual(self.get_wire(master)[1:5],bytes([0xfe,5,0,0xa1]))
                    self.kill_reset_pty(proc,slave)
                for endpoint in (path,alternate):
                    attempt=subprocess.run([BINARY,"--lab-read-only",tty,endpoint,
                                             "--synthetic-pty"],capture_output=True,timeout=2)
                    self.assertNotEqual(attempt.returncode,0)
                    self.assertFalse(select.select([master],[],[],.02)[0])
            finally:
                if proc.poll() is None:
                    proc.terminate();proc.wait(timeout=2)
                os.close(master);os.close(slave)

    def test_dirty_owner_missing_journal_same_endpoint_refuses_restart(self):
        with tempfile.TemporaryDirectory() as tmp:
            path=str(Path(tmp)/"bus.sock")
            master,slave=pty.openpty()
            tty=os.ttyname(slave)
            proc=self.launch(tty,path)
            try:
                with self.connect(proc,path) as sock:
                    self.context(sock,(1<<6))
                    self.request(sock,3,0xfe,0xa1,b"\xfe\xfe",True)
                    self.assertEqual(self.get_wire(master)[4],0xa1)
                    self.kill_reset_pty(proc,slave)
                os.unlink(path)
                os.unlink(path+".lease")
                proc=self.launch(tty,path)
                self.assertNotEqual(proc.wait(timeout=2),0)
                self.assertFalse(Path(path).exists())
                self.assertFalse(select.select([master],[],[],.03)[0])
            finally:
                if proc.poll() is None:
                    proc.terminate();proc.wait(timeout=2)
                os.close(master);os.close(slave)

    def test_crashed_mutation_revokes_affected_device_scope(self):
        with tempfile.TemporaryDirectory() as tmp:
            path=str(Path(tmp)/"bus.sock")
            master,slave=pty.openpty()
            tty=os.ttyname(slave)
            proc=self.launch(tty,path)
            try:
                with self.connect(proc,path) as sock:
                    gen=self.context(sock,(1<<4)|(1<<6))
                    self.request(sock,3,0x81,0x0e,b"\x02")
                    self.assertEqual(self.get_wire(master)[1:5],bytes([0x81,4,0,0x0e]))
                    os.write(master,frame(0x81,0x0e,b""))
                    self.assertEqual(decode(sock.recv(2048))[:2],(3,OK))
                    sock.sendall(encode(9,4,struct.pack("<QQIQQQQQ",gen,2,(1<<6)|(1<<8)|(1<<16),1,1,1,1,1)))
                    self.assertEqual(decode(sock.recv(2048))[:2],(4,OK))
                    mutation=bytes([0x81,4,0,0x11,2])
                    sock.sendall(encode(6,5,struct.pack("<QQIBBB",0,2,500,1,0,0)+bytes(14)+mutation))
                    self.assertEqual(self.get_wire(master)[4],0x11)
                    self.kill_reset_pty(proc,slave)
                proc=self.launch(tty,path)
                with self.connect(proc,path) as sock:
                    self.context(sock,(1<<4)|(1<<6))
                    # Even a different function on the affected motor cannot
                    # make an uncertain mutation safe by a new host epoch.
                    self.request(sock,3,0x81,0x0e,b"\x02")
                    self.assertEqual(decode(sock.recv(2048))[:2],(3,FENCED))
                    self.assertFalse(select.select([master],[],[],.03)[0])
            finally:
                if proc.poll() is None:
                    proc.terminate(); proc.wait(timeout=2)
                os.close(master); os.close(slave)

    def test_crashed_global_collection_refuses_restart(self):
        with tempfile.TemporaryDirectory() as tmp:
            path=str(Path(tmp)/"bus.sock")
            master,slave=pty.openpty()
            tty=os.ttyname(slave)
            proc=self.launch(tty,path)
            try:
                with self.connect(proc,path) as sock:
                    self.context(sock,(1<<0)|(1<<6))
                    self.request(sock,3,0xfe,0xa1,b"\xfe\xfe",True)
                    self.assertEqual(self.get_wire(master)[4],0xa1)
                    self.kill_reset_pty(proc,slave)
                proc=self.launch(tty,path)
                self.assertNotEqual(proc.wait(timeout=2),0)
                self.assertFalse(select.select([master],[],[],.03)[0])
            finally:
                if proc.poll() is None:
                    proc.terminate(); proc.wait(timeout=2)
                os.close(master); os.close(slave)

    def test_orphan_endpoint_without_journal_refuses_protocol_start(self):
        with tempfile.TemporaryDirectory() as tmp:
            path=str(Path(tmp)/"bus.sock")
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as old:
                old.bind(path)
            master,slave=pty.openpty()
            try:
                proc=self.launch(os.ttyname(slave),path)
                self.assertNotEqual(proc.wait(timeout=2),0)
                self.assertTrue(Path(path).exists())
            finally:
                os.close(master);os.close(slave)

    def test_corrupt_or_unknown_journal_fails_closed(self):
        for contents in (b"corrupt",b"\0"*80):
            with tempfile.TemporaryDirectory() as tmp:
                path=str(Path(tmp)/"bus.sock")
                journal=Path(path+".lease")
                journal.write_bytes(contents)
                journal.chmod(0o600)
                master,slave=pty.openpty()
                try:
                    proc=self.launch(os.ttyname(slave),path)
                    self.assertNotEqual(proc.wait(timeout=2),0)
                    self.assertEqual(journal.read_bytes(),contents)
                    self.assertFalse(Path(path).exists())
                finally:
                    os.close(master); os.close(slave)

if __name__=="__main__":
    unittest.main()
