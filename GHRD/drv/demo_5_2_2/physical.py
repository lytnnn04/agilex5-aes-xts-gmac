import json,mmap,socket,sys,ctypes,os
from pathlib import Path
from struct import pack
root=Path(__file__).parent
vectors=json.loads((root/'vectors.json').read_text())
key=bytes.fromhex('2718281828459045235360287471352631415926535897932384626433832795')
def run(kind,name,op,iv,segments,outlen,aad=0):
    with socket.socket(38,socket.SOCK_SEQPACKET,0) as tfm:
        tfm.bind((kind,name))
        tfm.setsockopt(279,1,key)
        if kind=='aead': tfm.setsockopt(279,5,None,16)
        conn,_=tfm.accept()
        with conn:
            cmd=[(279,3,pack('I',op)),(279,2,pack('I',16)+iv)]
            if aad: cmd.append((279,4,pack('I',aad)))
            # Distinct slices in a strided virtual region, for both send and receive.
            stride=mmap.PAGESIZE*2
            with mmap.mmap(-1,stride*len(segments)) as src, mmap.mmap(-1,stride*4) as dst:
                if kind=='skcipher':
                    for off in range(0,len(dst),mmap.PAGESIZE): dst[off]=1
                    base=ctypes.addressof(ctypes.c_char.from_buffer(dst))
                    with open('/proc/self/pagemap','rb',buffering=0) as pm:
                        pf=[]
                        for i in range(4):
                            pm.seek(((base+i*stride)//mmap.PAGESIZE)*8)
                            entry=int.from_bytes(pm.read(8),'little')
                            assert entry>>63 and entry & ((1<<55)-1)
                            pf.append(entry & ((1<<55)-1))
                        assert len(set(pf))==4
                        assert all(abs(b-a)>1 for a,b in zip(pf,pf[1:])), "adjacent physical pages"
                parts=[]
                for i,s in enumerate(segments):
                    src[i*stride:i*stride+len(s)]=s
                    parts.append(memoryview(src)[i*stride:i*stride+len(s)])
                sizes=[outlen//4]*3+[outlen-3*(outlen//4)] if kind=='skcipher' else [24,outlen-24]
                outs=[memoryview(dst)[i*stride:i*stride+n] for i,n in enumerate(sizes)]
                try:
                    assert conn.sendmsg(parts,cmd)==sum(map(len,segments))
                    n,*_=conn.recvmsg_into(outs)
                    assert n==outlen,(n,outlen)
                    return b''.join(bytes(s) for s in outs)
                finally:
                    for s in parts+outs: s.release()
def four(b): return [b[i:i+128] for i in range(0,len(b),128)]
if sys.argv[1]=='xts':
    print('Crypto API / skcipher / xts-aes-fpga',flush=True)
    for v,lba,pt,ct in vectors:
        p,c=bytes.fromhex(pt),bytes.fromhex(ct)
        iv=lba.to_bytes(16,'little')
        assert run('skcipher','xts-aes-fpga',1,iv,four(p),512)==c
        assert run('skcipher','xts-aes-fpga',0,iv,four(c),512)==p
        print('IEEE 1619 vector %d, LBA 0x%02x: ENC 512/512, DEC 512/512 bytes match' % (v,lba),flush=True)
    print('4 x 128-byte output fragments; nonadjacent physical pages verified via pagemap.')
else:
    iv=bytes(range(16))
    aad=(5).to_bytes(8,'little')+iv
    ct=bytes.fromhex('00112233445566778899aabbccddeeff')
    tag=bytes.fromhex('f41bde8267254697194188b06d938b99')
    print('Crypto API / aead / xts-gmac-aes-fpga',flush=True)
    dec=run('aead','xts-gmac-aes-fpga',0,iv,[aad,ct,tag],40,24)
    assert dec[:24]==aad
    enc=run('aead','xts-gmac-aes-fpga',1,iv,[aad,dec[24:]],56,24)
    assert enc==aad+ct+tag
    print('Ciphertext (16 bytes):',enc[24:40].hex())
    print('Tag from DE25-Nano:   ',enc[40:].hex())
    print('Tag from Questa:      ',tag.hex())
    print('Decrypt, re-encrypt, compare ciphertext and tag: PASS')
