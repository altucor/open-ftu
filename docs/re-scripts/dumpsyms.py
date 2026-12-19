import sys,subprocess
sys.path.insert(0,'/tmp/work/scripts')
import macho
d,secs,syms=macho.load(sys.argv[1])
pats=sys.argv[2:]
names=sorted(syms.items(),key=lambda x:x[1])
for i,(n,v) in enumerate(names):
    dn=subprocess.run(['llvm-cxxfilt',n],capture_output=True,text=True).stdout.strip()
    if any(p in dn for p in pats):
        nxt=names[i+1][1] if i+1<len(names) else v+64
        sz=min(nxt-v,256)
        b=macho.read(d,secs,v,sz)
        print(dn,hex(v),sz, b.hex() if b else None)
