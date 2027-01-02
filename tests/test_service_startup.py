# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
#
# This file may be distributed under the terms of the GNU General Public
# License version 3 or later.
#
# Part of K2 Unlocked Hardware Bus.
# Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

"""Actual native service CLI on host PTY; shim is explicit modeled TEMT only."""
import os, pty, select, socket, subprocess, tempfile, time, tty, unittest
from pathlib import Path
from client.native_test_abi import build_485_body, build_485_frame
from client.native_test_abi import (
    HELLO, HELLO_SNAPSHOT, SET_CONTEXT, CONTEXT, REQUEST, TRANSACTION,
    COMPLETE, FAULT_EVENT, FAULT, FAULT_EVENT_DATA, OK, INVALID, _encode, _decode,
)

BASE=Path(__file__).resolve().parents[1]
BIN=os.environ.get('K2_BUS_BIN',str(BASE/'build/k2-hardware-bus'))
SHIM=os.environ.get('K2_UART_FAULT_SHIM',str(BASE/'build/uart-fault-shim.so'))

class Service(unittest.TestCase):
    def setUp(self):
        self.tmp=tempfile.TemporaryDirectory()
        self.endpoint=str(Path(self.tmp.name)/'bus.sock')
        self.master,self.slave=pty.openpty()
        tty.setraw(self.slave)
        self.path=os.ttyname(self.slave)
        self.args=[BIN,'--serve',self.path,self.endpoint,
                   '--policy',str(BASE/'build/recovery-v1.conf'),
                   '--readiness-policy',os.environ['K2_BUS_READINESS_POLICY']]
        self.proc=None
        self.clients=[]
    def test_production_rejects_model_argument(self):
        self.start("delay_temt",extra=("--model","K2Plus"),expected=False)

    def test_service_rejects_physical_quiet_override(self):
        self.start("delay_temt",extra=("--quiet-us","0"),expected=False)

    def test_readiness_policy_rejects_missing_duplicate_unknown_and_bounds(self):
        path=Path(self.tmp.name)/"invalid-readiness.conf"
        valid="version=1\nmotor_xy_driver_ready_ms=1000\ncfs_topology_ready_ms=60000\n"
        invalid=[valid.replace("version=1","version=2"),
                 valid.replace("1000","49"),valid.replace("1000","5001"),
                 valid.replace("60000","60001"),valid.replace("60000","0"),
                 valid.replace("cfs_topology_ready_ms","unknown"),
                 valid+"motor_xy_driver_ready_ms=1000\n",
                 "version=1\nmotor_xy_driver_ready_ms=1000\n"]
        self.args[-1]=str(path)
        for data in invalid:
            with self.subTest(data=data):
                path.write_text(data);path.chmod(0o644)
                self.start("delay_temt",expected=False)
                self.proc.stderr.close()
        path.unlink()
        self.start("delay_temt",expected=False)

    def tearDown(self):
        for c in self.clients:c.close()
        if self.proc is not None:
            self.proc.terminate();self.proc.wait(timeout=3)
            if self.proc.stderr:self.proc.stderr.close()
        os.close(self.master);os.close(self.slave);self.tmp.cleanup()
    def start(self,mode=None,extra=(),expected=True,pass_fds=()):
        env=os.environ.copy()
        if mode:env.update(LD_PRELOAD=SHIM,K2_TEST_FAULT_TTY=self.path,K2_TEST_FAULT_MODE=mode)
        self.proc=subprocess.Popen(self.args+list(extra),env=env,stderr=subprocess.PIPE,pass_fds=pass_fds)
        if not expected:
            self.assertNotEqual(self.proc.wait(timeout=2),0)
            self.assertFalse(Path(self.endpoint).exists())
            self.assertFalse(select.select([self.master],[],[],.02)[0])
            return
        limit=time.monotonic()+2
        while not Path(self.endpoint).exists():
            self.assertLess(time.monotonic(),limit)
            self.assertIsNone(self.proc.poll(),self.proc.stderr.read() if self.proc.poll() is not None else None)
            time.sleep(.002)
    def connect(self):
        c=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET);c.settimeout(2)
        c.connect(self.endpoint);self.clients.append(c);return c
    def rpc(self,c,kind,ident,payload):
        c.sendall(_encode(kind,ident,payload))
        return _decode(c.recv(2048))
    def owner(self):
        c=self.connect()
        response=self.rpc(c,HELLO,1,b'K\x0f\x03');self.assertEqual(response[:3],(COMPLETE,1,OK))
        epoch,gen,*_=HELLO_SNAPSHOT.unpack(response[3])
        self.assertEqual(self.rpc(c,SET_CONTEXT,2,CONTEXT.pack(gen,1,0,1,1,1,1,1))[:3],(COMPLETE,2,OK))
        return c,epoch,gen
    def request_a2(self,c):
        body=build_485_body(1,0xa2)
        c.sendall(_encode(REQUEST,3,TRANSACTION.pack(0,1,10,1,0,0,0,bytes(12),0)+body))
        wire=build_485_frame(1,0xa2);self.assertTrue(select.select([self.master],[],[],1)[0])
        self.assertEqual(os.read(self.master,512),wire)
    def test_unsupported_actual_temt_refuses_before_socket_or_tx(self):
        self.start(expected=False)
    def test_nonempty_temt_refuses_before_socket_or_tx(self):
        self.start('stuck_temt',expected=False)
    def test_service_never_accepts_synthetic_pty(self):
        self.start('closure',extra=('--synthetic-pty',),expected=False)
    def test_service_never_accepts_lab_marker(self):
        self.start('closure',extra=('--scribbler-lab-marker','/tmp/irrelevant'),expected=False)
    def test_normal_protocol_owner_and_addressed_read(self):
        self.start('closure')
        c,_,_=self.owner()
        second=self.connect()
        self.assertEqual(self.rpc(second,HELLO,1,b'K\x0f\x03')[:3],(COMPLETE,1,INVALID))
        self.request_a2(c)
        reply=build_485_frame(1,0xa2,bytes([1,0,1])+bytes(11));os.write(self.master,reply)
        self.assertEqual(_decode(c.recv(2048)),(COMPLETE,3,OK,reply))
        self.assertFalse(select.select([self.master],[],[],.02)[0])
    def test_capabilities_bound_to_authenticated_hello_not_model(self):
        self.start("closure")
        c=self.connect()
        for ident,claim in enumerate((b"K",b"K\x03",b"K\x00\x00",
                                      b"K\x13\x00",b"K\x03\x04"),1):
            self.assertEqual(self.rpc(c,HELLO,ident,claim)[:3],(COMPLETE,ident,INVALID))
        packet=self.rpc(c,HELLO,6,b"K\x03\x00")
        self.assertEqual(packet[:3],(COMPLETE,6,OK))
        epoch,gen,seq,motors,cfs,expected,belts=HELLO_SNAPSHOT.unpack(packet[3])
        self.assertEqual((motors,cfs,expected,belts),(0,0,3,0))
        self.assertEqual(self.rpc(c,HELLO,7,b"K\x0f\x03")[:3],(COMPLETE,7,INVALID))
        self.assertEqual(self.rpc(c,SET_CONTEXT,8,CONTEXT.pack(gen,1,1|16|32,1,1,1,1,1))[:3],
                         (COMPLETE,8,OK))
        for ident,body in ((9,build_485_body(0x83,0x0e,b"\x02")),
                           (10,build_485_body(0x21,0x00))):
            req=TRANSACTION.pack(0,1,100,1,0,0,0,bytes(12),0)+body
            self.assertEqual(self.rpc(c,REQUEST,ident,req)[:3],(COMPLETE,ident,INVALID))
        # Even configured X cannot mutate/read runtime state until exact
        # addressed startup observation establishes wire presence.
        body=build_485_body(0x81,0x05,b"\x04")
        req=TRANSACTION.pack(0,1,100,1,0,0,0,bytes(12),0)+body
        self.assertEqual(self.rpc(c,REQUEST,11,req)[:3],(COMPLETE,11,INVALID))
        self.assertFalse(select.select([self.master],[],[],.02)[0])

    def test_clean_quiesce_rebinds_fresh_capability_generation(self):
        self.start("closure")
        old,_,gen=self.owner()
        self.assertEqual(self.rpc(old,SET_CONTEXT,3,CONTEXT.pack(gen,2,1|64,1,1,1,1,1))[:3],
                         (COMPLETE,3,OK))
        self.assertEqual(self.rpc(old,12,4,__import__("struct").pack("<QQ",gen,2))[:3],
                         (COMPLETE,4,OK))
        new=self.connect()
        result=self.rpc(new,HELLO,1,b"K\x03\x00")
        self.assertEqual(result[:3],(COMPLETE,1,OK))
        _,generation,_,motors,cfs,configured,belts=HELLO_SNAPSHOT.unpack(result[3])
        self.assertNotEqual(generation,gen)
        self.assertEqual((motors,cfs,configured,belts),(0,0,3,0))
        self.assertFalse(select.select([self.master],[],[],.02)[0])

    def test_v3_peer_refused_before_uart(self):
        self.start("closure")
        old=self.connect()
        claim=bytearray(_encode(HELLO,1,b"K"));claim[2]=3
        old.sendall(claim);self.assertEqual(old.recv(2048),b"")
        self.assertFalse(select.select([self.master],[],[],.02)[0])
        self.owner()

    def test_ready_fd_signals_once_after_real_startup_no_client_no_tx(self):
        r,w=os.pipe()
        try:
            self.start("closure",extra=("--ready-fd",str(w)),pass_fds=(w,))
            os.close(w);w=-1
            self.assertTrue(select.select([r],[],[],1)[0])
            self.assertEqual(os.read(r,32),b"\n")
            self.assertTrue(select.select([r],[],[],1)[0])
            self.assertEqual(os.read(r,32),b"")
            self.assertIsNone(self.proc.poll())
            self.assertFalse(select.select([self.master],[],[],.02)[0])
        finally:
            if w>=0:os.close(w)
            os.close(r)

    def test_ready_fd_never_signals_failed_uart_preflight(self):
        r,w=os.pipe()
        try:
            self.start("stuck_temt",extra=("--ready-fd",str(w)),pass_fds=(w,),expected=False)
            os.close(w);w=-1
            self.assertTrue(select.select([r],[],[],1)[0])
            self.assertEqual(os.read(r,32),b"")
        finally:
            if w>=0:os.close(w)
            os.close(r)

    def test_temt_unsupported_after_write_is_terminal_no_replay(self):
        self.start('unsupported_after_tx')
        c,epoch,gen=self.owner()
        self.request_a2(c)
        packet=_decode(c.recv(2048))
        self.assertEqual((packet[0],packet[2]),(FAULT_EVENT,FAULT))
        self.assertEqual(FAULT_EVENT_DATA.unpack(packet[3]),(epoch,gen,3,0,2))
        self.assertFalse(select.select([self.master],[],[],.02)[0])
        self.assertNotEqual(self.proc.wait(timeout=2),0)
if __name__=='__main__':unittest.main()
