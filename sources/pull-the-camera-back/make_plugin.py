import struct
def sub(t,d): return t+struct.pack('<H',len(d))+d
def zs(s): return s.encode()+b'\0'
def ws(s): return struct.pack('<H',len(s))+s.encode()
def rec(t,fl,fid,d): return t+struct.pack('<IIIIHH',len(d),fl,fid,0,44,0)+d
Q=0x01000800
vm=struct.pack('<HHH',5,2,1)+ws('PTCB_Menu')+b'\0'+struct.pack('<H',0)
vm+=b'\x02'+struct.pack('<H',0)+ws('')+struct.pack('<H',1)+struct.pack('<HhI',0,0,Q)+struct.pack('<HHH',5,2,1)+ws('SKI_PlayerLoadGameAlias')+b'\0'+struct.pack('<H',0)
q=sub(b'EDID',zs('PTCB_MenuQuest'))+sub(b'VMAD',vm)+sub(b'FULL',zs('Pull the Camera Back'))+sub(b'DNAM',bytes.fromhex('010000ff0000000000000000'))+sub(b'NEXT',b'')+sub(b'ANAM',struct.pack('<I',1))
q+=sub(b'ALST',struct.pack('<I',0))+sub(b'ALID',zs('PlayerAlias'))+sub(b'FNAM',struct.pack('<I',0))+sub(b'ALFR',struct.pack('<I',0x14))+sub(b'VTCK',struct.pack('<I',0))+sub(b'ALED',b'')
r=rec(b'QUST',0,Q,q); g=b'GRUP'+struct.pack('<I4sIII',len(r)+24,b'QUST',0,0,0)+r
h=sub(b'HEDR',struct.pack('<fII',1.70,2,0x801))+sub(b'CNAM',zs('shazarburnt'))+sub(b'SNAM',zs('Pull the Camera Back 1.0.0 - two sliders for how far the mouse wheel pulls the third person camera back.'))+sub(b'MAST',zs('Skyrim.esm'))+sub(b'DATA',bytes(8))
open('PullTheCameraBack.esp','wb').write(rec(b'TES4',0x200,0,h)+g)
