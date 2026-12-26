#!/usr/bin/env python3
"""Make the emulated phone's eMMC: 16 GiB with the J5's partitions, empty.
Usage: mkdisk.py OUT.raw   (sparse)"""
import struct, sys, uuid, zlib
S=512; TOTAL=16<<30; M=1<<20
PARTS=[("BOTA0",4),("BOTA1",4),("EFS",20),("m9kefs1",4),("m9kefs2",4),("m9kefs3",4),("CPEFS",4),("PARAM",4),
 ("BOOT",32),("RECOVERY",38),("OTA",8),("RADIO",40),("TOMBSTONES",1),("DNT",1),("PERSISTENT",1),("STEADY",1),("PERSDATA",9),
 ("SYSTEM",3000),("CACHE",200),("HIDDEN",50),("USERDATA",0)]
def layout():
    at=4*M; out={}
    for n,mb in PARTS:
        size=mb*M if mb else (TOTAL-at-4*M)
        out[n]=(at,size); at+=size
    return out
def main(p):
    t=uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4").bytes_le; e=b""
    for n,(a,s) in layout().items():
        e+=t+uuid.uuid5(uuid.NAMESPACE_DNS,"j5-"+n).bytes_le+struct.pack("<3Q",a//S,(a+s)//S-1,0)+n.encode("utf-16le").ljust(72,b"\0")
    e=e.ljust(128*128,b"\0"); last=TOTAL//S-1; disk=uuid.uuid5(uuid.NAMESPACE_DNS,"j5").bytes_le
    def head(me,other,tab):
        h=struct.pack("<8s4I4Q16sQ3I",b"EFI PART",0x10000,92,0,0,me,other,34,last-33,disk,tab,128,128,zlib.crc32(e))
        return (h[:16]+struct.pack("<I",zlib.crc32(h))+h[20:]).ljust(S,b"\0")
    mbr=b"\0"*446+struct.pack("<B3sB3sII",0,b"\0\2\0",0xee,b"\xff\xff\xff",1,min(last,0xffffffff))+b"\0"*48+b"\x55\xaa"
    with open(p,"wb") as f:
        f.truncate(TOTAL); f.write(mbr+head(1,last,2)+e); f.seek((last-32)*S); f.write(e+head(last,1,last-32))
if __name__=="__main__":
    main(sys.argv[1])
    if len(sys.argv)>2:     # SHRP, as if Odin had written it
        b=open(sys.argv[2],"rb").read(); a,s=layout()["RECOVERY"]; assert len(b)<=s
        with open(sys.argv[1],"r+b") as f: f.seek(a); f.write(b)
    for n,(a,s) in layout().items(): print(n,a,s)
