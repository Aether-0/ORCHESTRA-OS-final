#!/usr/bin/env python3
import subprocess as sp,sys,pathlib,time,os,shutil
P=pathlib.Path
image=P('out/ORCHESTRA-OS-RC6-amd64.iso')
fw=sys.argv[1]
mode=sys.argv[2]
actions=sys.argv[3] if len(sys.argv)>3 else '1'
name='tests/'+fw+'-'+mode
serial=P(name+'.serial')
serial.write_bytes(b'')
args=['qemu-system-x86_64','-L','vmdata','-machine','q35,accel=tcg','-cpu','max','-m','1536','-smp','2','-nic','none','-display','none','-serial','file:'+str(serial),'-monitor','stdio','-no-reboot']
if fw=='uefi':
    ov='tools/usr/share/OVMF/OVMF_'
    shutil.copy(ov+'VARS_4M.fd',name+'.fd')
    args+=['-drive','if=pflash,unit=0,format=raw,readonly=on,file='+ov+'CODE_4M.fd','-drive','if=pflash,unit=1,format=raw,file='+name+'.fd']
if mode=='usb':
    drive=name+'.raw'
    shutil.copyfile(image,drive)
    with open(drive,'r+b') as f: f.truncate(4*1024**3)
    args+=['-device','qemu-xhci,id=xhci','-drive','if=none,id=stick,file='+drive+',format=raw,readonly=on','-device','usb-storage,drive=stick,bus=xhci.0,bootindex=1','-device','usb-kbd,bus=xhci.0']
else:
    args+=['-cdrom',str(image),'-boot','d']
def cmd(s):
    q.stdin.write((s+'\n').encode())
    q.stdin.flush()
    time.sleep(.18)
def snap(suffix):
    cmd('screendump '+name+'-'+suffix+'.ppm')
def typekeys(text):
    for key in text+'\n':
        cmd('sendkey '+('ret' if key=='\n' else key)+' 45')
def expect(token,sec=90):
    global start
    end=time.monotonic()+sec
    while time.monotonic()<end:
        raw=serial.read_bytes().decode(errors='replace')
        pos=raw.find(token,start)
        if pos>=0:
            print(raw[start:pos+len(token)].strip()[-370:],flush=True)
            start=pos+len(token)
            return raw
        if q.poll()!=None: raise RuntimeError(f'QEMU exited {q.returncode} before {token}: {raw[-340:]}')
        time.sleep(.25)
    if q.poll()==None: snap('timeout')
    raise Exception('missing '+token+' output='+raw[-340:])
q=sp.Popen(args,stdin=sp.PIPE,stdout=sp.DEVNULL)
start=0
try:
    time.sleep(8)
    snap('boot')
    expect('ORCH READY disabled',120)
    time.sleep(.3)
    snap('menu')
    for act in actions:
        typekeys(act)
        if act in '345':
            expect('ORCH CONFIRM')
            typekeys('yes')
        expect('ORCH DONE state=disabled',180)
        time.sleep(.3)
        snap(act)
        typekeys('')
        expect('ORCH READY disabled')
    typekeys('q')
    expect('ORCH POWEROFF',15)
    assert q.wait(timeout=10)==0
    log=serial.read_text(errors='replace')
    assert ('ORCH START '+fw.upper()) in log
    assert log.count('ORCH TIMING REPORT') == actions.lower().count('t')
    for act in dict.fromkeys(actions):
        if act in '12345':
            label=['preflight','userspace','fair','adaptive','original'][int(act)-1]
            results=[line for line in log.splitlines() if line.startswith(('ORCH PASS '+label,'ORCH WARN '+label))]
            assert len(results)==actions.count(act), (label,results)
            for result in results:
                if result.startswith('ORCH WARN '):
                    assert act in '245' and 'Repeat.' in result
                    print('TIMING WARNING',result,flush=True)
    assert all(k not in log for k in ['ORCH FAIL','ORCH BLOCKED','ORCH STOP','ORCH Cancelled'])
    print('VERIFIED',fw,mode,actions,flush=True)
finally:
    if q.poll()==None:
        q.terminate()
        q.wait(timeout=6)
    if mode=='usb':P(drive).unlink(missing_ok=True)
