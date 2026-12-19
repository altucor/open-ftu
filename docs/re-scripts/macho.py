import struct,sys
def load(path,arch='x86_64'):
    d=open(path,'rb').read()
    mg=struct.unpack('>I',d[:4])[0]
    if mg==0xcafebabe:
        n=struct.unpack('>I',d[4:8])[0]
        for i in range(n):
            ct,cs,off,sz,al=struct.unpack('>5I',d[8+i*20:28+i*20])
            if (arch=='x86_64' and ct==0x01000007) or (arch=='i386' and ct==7):
                d=d[off:off+sz];break
    magic=struct.unpack('<I',d[:4])[0]
    is64=magic==0xfeedfacf
    hdr=32 if is64 else 28
    ncmds=struct.unpack('<I',d[16:20])[0]
    off=hdr;secs=[];syms={}
    for _ in range(ncmds):
        cmd,sz=struct.unpack('<II',d[off:off+8])
        if cmd==0x19 or cmd==1:
            if is64:
                segname=d[off+8:off+24];vm,vs,fo,fs=struct.unpack('<4Q',d[off+24:off+56]);ns=struct.unpack('<I',d[off+64:off+68])[0];so=off+72;ss=80
            else:
                vm,vs,fo,fs=struct.unpack('<4I',d[off+24:off+40]);ns=struct.unpack('<I',d[off+48:off+52])[0];so=off+56;ss=68
            for j in range(ns):
                s=d[so+j*ss:so+(j+1)*ss]
                name=s[:16].rstrip(b'\0').decode();seg=s[16:32].rstrip(b'\0').decode()
                if is64: addr,size,fo2=struct.unpack('<QQI',s[32:52])
                else: addr,size,fo2=struct.unpack('<III',s[32:44])
                secs.append((seg,name,addr,size,fo2))
        if cmd==2:
            symoff,nsyms,stroff,strsize=struct.unpack('<4I',d[off+8:off+24])
            es=16 if is64 else 12
            for k in range(nsyms):
                e=d[symoff+k*es:symoff+(k+1)*es]
                if is64: sx,ty,sc,de,val=struct.unpack('<IBBHQ',e)
                else: sx,ty,sc,de,val=struct.unpack('<IBBHI',e)
                nm=d[stroff+sx:d.index(b'\0',stroff+sx)].decode('latin1')
                if sc: syms[nm]=val
        off+=sz
    return d,secs,syms
def read(d,secs,addr,n):
    for seg,name,a,s,fo in secs:
        if a<=addr<a+s:
            if fo==0: return b'\0'*n
            return d[fo+addr-a:fo+addr-a+n]
    return None
