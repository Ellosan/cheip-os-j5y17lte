#!/usr/bin/env python3
"""Make SHRP startable in the emulator: SHRP's files with the J5's Linux 7.3
kernel. Usage: shrp4emu.py SHRP_recovery.img CHEIP_2-sdcard-boot.img TOOLS_DIR OUT"""
import gzip,hashlib,lzma,struct,sys,os
def parts(p):
    d=open(p,'rb').read(); ks,_,rs,_,ss,_,_,pg,ds=struct.unpack_from('<9I',d,8); up=lambda n:(n+pg-1)//pg*pg
    o=pg; r=[]
    for n in (ks,rs,ss,ds): r.append(d[o:o+n]); o+=up(n)
    return d[:pg],r,up
def unpack(b): return gzip.decompress(b) if b[:2]==b'\x1f\x8b' else lzma.decompress(b)
def entry(n,data,mode,i):
    n=n.encode()+b'\0'; h=b'070701'+b''.join(b'%08x'%x for x in (i,mode,0,0,1,0,len(data),0,0,0,0,len(n),0))
    return (h+n).ljust((len(h+n)+3)//4*4,b'\0')+data.ljust((len(data)+3)//4*4,b'\0')
def main(shrp,cheip,tools,out):
    _,(_,sr,_,_),_=parts(shrp); h,(k,_,_,dt),up=parts(cheip)
    c=unpack(sr); p=0; o=bytearray()
    while True:
        f=[int(c[p+6+8*i:p+14+8*i],16) for i in range(13)]; n=c[p+110:p+110+f[11]-1].decode()
        a=(p+110+f[11]+3)&~3; e=(a+f[6]+3)&~3
        if n=='TRAILER!!!': break
        if n=='init': o+=entry('init.shrp',c[a:a+f[6]],f[1],900001)
        else: o+=c[p:e]
        p=e
    for i,(n,data,m) in enumerate([('emu',b'',0o40755),('init',open(tools+'/emu-init','rb').read(),0o100755),
        ('emu/busybox',open(tools+'/busybox','rb').read(),0o100755),('emu/imagis.ko',open(tools+'/imagis.ko','rb').read(),0o100644),
        ('emu/evdev.ko',open(tools+'/evdev.ko','rb').read(),0o100644),('emu/libemuashmem.so',open(tools+'/libemuashmem.so','rb').read(),0o100755),
        ('emu/ld-musl-aarch64.so.1',open(tools+'/ld-musl-aarch64.so.1','rb').read(),0o100755),
        ('lib',b'',0o40755),('lib/ld-musl-aarch64.so.1',open(tools+'/ld-musl-aarch64.so.1','rb').read(),0o100755),('system/etc',b'',0o40755)]):
        o+=entry(n,data,m,900010+i)
    o+=entry('TRAILER!!!',b'',0,0); r=gzip.compress(bytes(o),9,mtime=0)
    h=bytearray(h); struct.pack_into('<I',h,16,len(r)); s=hashlib.sha1()
    for x in (k,r,b'',dt): s.update(x+struct.pack('<I',len(x)))
    h[576:608]=s.digest().ljust(32,b'\0'); img=bytes(h)
    for x in (k,r,dt): img+=x.ljust(up(len(x)),b'\0')
    assert len(img)<=38<<20,len(img); open(out,'wb').write(img); print(out,len(img))
if __name__=='__main__': main(*sys.argv[1:])
