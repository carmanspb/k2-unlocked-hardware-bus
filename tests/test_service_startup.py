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
        self.args=[BIN,'--serve',self.path,self.endpoint,'--model','plus',
                   '--policy',str(BASE/'build/recovery-v1.conf')]
        self.proc=None
        self.clients=[]
    def tearDown(self):
        for c in self.clients:c.close()
        if self.proc is not None:
            self.proc.terminate();self.proc.wait(timeout=3)
            if self.proc.stderr:self.proc.stderr.close()
        os.close(self.master);os.close(self.slave);self.tmp.cleanup()
    def start(self,mode=None,extra=(),expected=True):
        env=os.environ.copy()
        if mode:env.update(LD_PRELOAD=SHIM,K2_TEST_FAULT_TTY=self.path,K2_TEST_FAULT_MODE=mode)
        self.proc=subprocess.Popen(self.args+list(extra),env=env,stderr=subprocess.PIPE)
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
        response=self.rpc(c,HELLO,1,b'K');self.assertEqual(response[:3],(COMPLETE,1,OK))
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
        self.assertEqual(self.rpc(second,HELLO,1,b'K')[:3],(COMPLETE,1,INVALID))
        self.request_a2(c)
        reply=build_485_frame(1,0xa2,bytes([1,0,1])+bytes(11));os.write(self.master,reply)
        self.assertEqual(_decode(c.recv(2048)),(COMPLETE,3,OK,reply))
        self.assertFalse(select.select([self.master],[],[],.02)[0])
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
