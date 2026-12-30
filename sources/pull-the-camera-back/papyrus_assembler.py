"""Papyrus assembly (.pas) -> .pex, and a reader that turns any .pex into plain tuples so two files can be compared."""
import struct,re,sys,time
OPS='NOP IADD FADD ISUB FSUB IMUL FMUL IDIV FDIV IMOD NOT INEG FNEG ASSIGN CAST COMPAREEQ COMPARELT COMPARELTE COMPAREGT COMPAREGTE JUMP JUMPT JUMPF CALLMETHOD CALLPARENT CALLSTATIC RETURN STRCAT PROPGET PROPSET ARRAYCREATE ARRAYLENGTH ARRAYGET ARRAYSET ARRAYFIND ARRAYRFIND'.split()
AL={'FMULTIPLY':'FMUL','IMULTIPLY':'IMUL','FDIVIDE':'FDIV','IDIVIDE':'IDIV','FSUBTRACT':'FSUB','ISUBTRACT':'ISUB','FNEGATE':'FNEG','INEGATE':'INEG','COMPARE_EQ':'COMPAREEQ','COMPARE_LT':'COMPARELT','COMPARE_LTE':'COMPARELTE','COMPARE_GT':'COMPAREGT','COMPARE_GTE':'COMPAREGTE','CMP_EQ':'COMPAREEQ','CMP_LT':'COMPARELT','CMP_LTE':'COMPARELTE','CMP_GT':'COMPAREGT','CMP_GTE':'COMPAREGTE','ARRAY_CREATE':'ARRAYCREATE','ARRAY_LENGTH':'ARRAYLENGTH','ARRAY_GETELEMENT':'ARRAYGET','ARRAY_SETELEMENT':'ARRAYSET','ARRAYGETELEMENT':'ARRAYGET','ARRAYSETELEMENT':'ARRAYSET','ARRAY_FINDELEMENT':'ARRAYFIND','ARRAY_RFINDELEMENT':'ARRAYRFIND'}
FIX=[0]+[3]*9+[2]*5+[3]*5+[1,2,2,3,2,3,1,3,3,3,2,2,3,3,4,4]
def toks(l):
    out=[];i=0
    while i<len(l):
        c=l[i]
        if c in ' \t': i+=1; continue
        if c==';': break
        if c=='"':
            j=i+1;s=''
            while l[j]!='"':
                if l[j]=='\\': j+=1; s+={'n':'\n','t':'\t','\\':'\\','"':'"'}[l[j]]
                else: s+=l[j]
                j+=1
            out.append(('s',s)); i=j+1
        else:
            j=i
            while j<len(l) and l[j] not in ' \t;': j+=1
            out.append(('w',l[i:j])); i=j
    m=re.search(r';@line (\d+)\s*$',l)
    return out,int(m.group(1)) if m else 0
def val(t):
    k,v=t
    if k=='s': return ('str',v)
    if re.fullmatch(r'-?\d+',v): return ('int',int(v))
    if re.fullmatch(r'-?0x[0-9a-fA-F]+',v): return ('int',int(v,16))
    if re.fullmatch(r'-?\d*\.\d+([eE][-+]?\d+)?|-?\d+[eE][-+]?\d+',v): return ('float',struct.unpack('<f',struct.pack('<f',float(v)))[0])
    if v.lower() in('true','false'): return ('bool',v.lower()=='true')
    if v.lower()=='none': return ('none',None)
    return ('id',v)
class P:
    def __init__(s,text):
        s.L=[x for x in (toks(l) for l in text.replace('\r','').split('\n')) if x[0]]; s.i=0
    def peek(s): return s.L[s.i][0][0][1].lower()
    def next(s): x=s.L[s.i]; s.i+=1; return x
    def arg(s,k=1):
        t,_=s.next(); return t[k][1] if len(t)>k else ''
def func(p,name,extra):
    f=dict(name=name,flags=(1 if 'static' in extra else 0)|(2 if 'native' in extra else 0),uf=0,doc='',ret='None',params=[],locals=[],code=[],lines=[])
    while True:
        k=p.peek()
        if k=='.userflags': f['uf']=int(p.arg())
        elif k=='.docstring': f['doc']=p.arg()
        elif k=='.return': f['ret']=p.arg()
        elif k in('.param','.local'): t,_=p.next(); f['params' if k=='.param' else 'locals'].append((t[1][1],t[2][1]))
        elif k=='.code':
            p.next(); lab={}; raw=[]
            while p.peek()!='.endcode':
                t,ln=p.next(); w=t[0][1]
                if w.endswith(':') and len(t)==1: lab[w[:-1].lower()]=len(raw); continue
                raw.append((w.upper(),t[1:],ln))
            p.next()
            for n,(w,a,ln) in enumerate(raw):
                w=AL.get(w,w); op=OPS.index(w); args=[]
                for t in a:
                    if t[0]=='w' and w.startswith('JUMP') and t[1].lower() in lab and t is a[-1]: args.append(('int',lab[t[1].lower()]-n))
                    else: args.append(val(t))
                fx=FIX[op]
                assert len(args)>=fx if w.startswith('CALL') else len(args)==fx,(w,a)
                f['code'].append((op,args)); f['lines'].append(ln)
            if not any(f['lines']): f['lines']=[]
        elif k=='.endfunction': p.next(); return f
        else: p.next()
def parse(text):
    p=P(text); o=dict(flags=[],vars=[],props=[],states=[],auto='',uf=0,doc='')
    while p.i<len(p.L):
        k=p.peek()
        if k=='.source': o['src']=p.arg()
        elif k=='.modifytime': o['mt']=int(p.arg())
        elif k=='.compiletime': o['ct']=int(p.arg())
        elif k=='.flag': t,_=p.next(); o['flags'].append((t[1][1],int(t[2][1])))
        elif k=='.object': t,_=p.next(); o['name']=t[1][1]; o['parent']=t[2][1] if len(t)>2 else ''; 
        elif k=='.userflags': o['uf']=int(p.arg())
        elif k=='.docstring': o['doc']=p.arg()
        elif k=='.autostate': o['auto']=p.arg()
        elif k=='.variable':
            t,_=p.next(); v=[t[1][1],t[2][1],0,('none',None)]
            while p.peek()!='.endvariable':
                if p.peek()=='.userflags': v[2]=int(p.arg())
                elif p.peek()=='.initialvalue': t,_=p.next(); v[3]=val(t[1])
                else: p.next()
            p.next(); o['vars'].append(tuple(v))
        elif k=='.property':
            t,_=p.next(); r=dict(name=t[1][1],type=t[2][1],uf=0,doc='',auto=None,get=None,set=None)
            while p.peek()!='.endproperty':
                q=p.peek()
                if q=='.userflags': r['uf']=int(p.arg())
                elif q=='.docstring': r['doc']=p.arg()
                elif q=='.autovar': r['auto']=p.arg()
                elif q=='.function': t,_=p.next(); r[t[1][1].lower()]=func(p,t[1][1],[x[1].lower() for x in t[2:]])
                else: p.next()
            p.next(); o['props'].append(r)
        elif k=='.state':
            t,_=p.next(); st=[t[1][1] if len(t)>1 else '',[]]
            while p.peek()!='.endstate':
                if p.peek()=='.function': t,_=p.next(); st[1].append(func(p,t[1][1],[x[1].lower() for x in t[2:]]))
                else: p.next()
            p.next(); o['states'].append(st)
        else: p.next()
    return o
def write(o,user='',machine=''):
    S=[];ix={}
    def si(s):
        if s not in ix: ix[s]=len(S); S.append(s)
        return struct.pack('>H',ix[s])
    h=struct.pack
    def ps(s): b=s.encode('utf-8'); return h('>H',len(b))+b
    def vd(v):
        k,x=v
        return {'none':lambda:b'\0','id':lambda:b'\1'+si(x),'str':lambda:b'\2'+si(x),'int':lambda:b'\3'+h('>i',x),'float':lambda:b'\4'+h('>f',x),'bool':lambda:b'\5'+h('B',x)}[k]()
    def fn(f):
        b=si(f['ret'])+si(f['doc'])+h('>IB',f['uf'],f['flags'])
        for k in('params','locals'): b+=h('>H',len(f[k]))+b''.join(si(n)+si(t) for n,t in f[k])
        b+=h('>H',len(f['code']))
        for op,a in f['code']:
            b+=h('B',op); fx=FIX[op]; b+=b''.join(vd(x) for x in a[:fx])
            if 23<=op<=25: b+=vd(('int',len(a)-fx))+b''.join(vd(x) for x in a[fx:])
        return b
    body=si(o['parent'])+si(o['doc'])+h('>I',o['uf'])+si(o['auto'])
    body+=h('>H',len(o['vars']))+b''.join(si(n)+si(t)+h('>I',u)+vd(v) for n,t,u,v in o['vars'])
    body+=h('>H',len(o['props']))
    dbg=[]
    for r in o['props']:
        fl=7 if r['auto'] else (1 if r['get'] else 0)|(2 if r['set'] else 0)
        body+=si(r['name'])+si(r['type'])+si(r['doc'])+h('>IB',r['uf'],fl)
        if r['auto']: body+=si(r['auto'])
        else:
            for n,k in((1,'get'),(2,'set')):
                if r[k]: body+=fn(r[k]); dbg.append((r['name'],'',n,r[k]['lines']))
    dbg2=[]
    body+=h('>H',len(o['states']))
    for n,fs in o['states']:
        body+=si(n)+h('>H',len(fs))
        for f in fs: body+=si(f['name'])+fn(f); dbg2.append((n,f['name'],0,f['lines']))
    obj=si(o['name'])+h('>I',len(body)+4)+body
    fl=h('>H',len(o['flags']))+b''.join(si(n)+h('B',i) for n,i in o['flags'])
    d=h('>BQH',1,o['mt'],len(dbg)+len(dbg2))
    for a,b,t,ls in dbg: d+=si(o['name'])+si('')+si(a)+h('>BH',t,len(ls))+b''.join(h('>H',x) for x in ls)
    for a,b,t,ls in dbg2: d+=si(o['name'])+si(a)+si(b)+h('>BH',t,len(ls))+b''.join(h('>H',x) for x in ls)
    st=h('>H',len(S))+b''.join(ps(s) for s in S)
    return h('>IBBHQ',0xFA57C0DE,3,2,1,o['ct'])+ps(o['src'])+ps(user)+ps(machine)+st+d+fl+h('>H',1)+obj
def read(d):
    p=[0]
    def u(f): r=struct.unpack_from('>'+f,d,p[0])[0]; p[0]+=struct.calcsize('>'+f); return r
    def s(): n=u('H'); r=d[p[0]:p[0]+n].decode('utf-8','replace'); p[0]+=n; return r
    assert u('I')==0xFA57C0DE; ver=(u('B'),u('B'),u('H')); u('Q'); hd=(s(),s(),s()); T=[s() for _ in range(u('H'))]; t=lambda:T[u('H')].lower() if 1 else 0
    T2=T
    def ts(): return T2[u('H')]
    def vd():
        k=u('B'); return (k,None if k==0 else ts() if k in(1,2) else u('i') if k==3 else u('f') if k==4 else u('B'))
    dbg=[]
    if u('B'):
        u('Q')
        for _ in range(u('H')): dbg.append((ts().lower(),ts().lower(),ts().lower(),u('B'),[u('H') for _ in range(u('H'))]))
    fl=[(ts(),u('B')) for _ in range(u('H'))]
    def fn():
        r=[t(),ts(),u('I'),u('B'),[(t(),t()) for _ in range(u('H'))],[(t(),t()) for _ in range(u('H'))]]; c=[]
        for _ in range(u('H')):
            op=u('B'); a=[vd() for _ in range(FIX[op])]
            if 23<=op<=25: n=vd()[1]; a+=[vd() for _ in range(n)]
            c.append((op,[(k,x.lower() if k==1 else x) for k,x in a]))
        return r+[c]
    out=[]
    for _ in range(u('H')):
        nm=t(); st=p[0]; sz=u('I'); o=[nm,t(),ts(),u('I'),t(),[(t(),t(),u('I'),vd()) for _ in range(u('H'))]]; pr=[]
        for _ in range(u('H')):
            x=[t(),t(),ts(),u('I'),u('B')]
            if x[4]&4: x.append(t())
            else:
                if x[4]&1: x.append(fn())
                if x[4]&2: x.append(fn())
            pr.append(x)
        o.append(pr); o.append([(t(),[(t(),fn()) for _ in range(u('H'))]) for _ in range(u('H'))]); assert p[0]-st==sz; out.append(o)
    assert p[0]==len(d),(p[0],len(d)); return dict(ver=ver,hd=hd,dbg=dbg,flags=fl,objs=out,strings=len(T))
if __name__=='__main__':
    o=parse(open(sys.argv[1]).read()); b=write(o); read(b); open(sys.argv[2],'wb').write(b); print(sys.argv[2],len(b),'bytes')
