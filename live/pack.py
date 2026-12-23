#!/usr/bin/env python3
import stat,sys,pathlib,os
P=pathlib.Path
root=P(sys.argv[1])
f=sys.stdout.buffer
def pad(): f.write(b'\0'*(-f.tell()%4))
def item(name,mode,data=b'',dev=(0,0)):
 global ino
 ino+=1
 raw=name.encode()+b'\0'
 hdr=b'070701'+b''.join(f'{x:08x}'.encode() for x in [ino,mode,0,0,2 if stat.S_ISDIR(mode) else 1,0,len(data),0,0,*dev,len(raw),0])
 assert len(hdr)==110
 f.write(hdr+raw);pad();f.write(data);pad()
ino=0
for p in sorted(root.rglob('*')):
 mode=p.lstat().st_mode
 name=p.relative_to(root).as_posix()
 item(name,mode,p.read_bytes() if stat.S_ISREG(mode) else os.readlink(p).encode() if stat.S_ISLNK(mode) else b'')
item('dev/console',stat.S_IFCHR|0o600,dev=(5,1))
item('dev/null',stat.S_IFCHR|0o666,dev=(1,3))
item('TRAILER!!!',0); f.write(b'\0'*(-f.tell()%512))
