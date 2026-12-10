import socket,struct
key=bytes.fromhex('11754cd72aec309bf52f7687212e8957')
iv=bytes.fromhex('3c819d9a9bed087615030b65')
want=bytes.fromhex('250327c674aaf477aef2675748cf6971')
with socket.socket(38,socket.SOCK_SEQPACKET,0) as p:
    p.bind(('aead','gcm-aes-ce'))
    p.setsockopt(279,1,key)
    p.setsockopt(279,5,None,16)
    c,_=p.accept()
    with c:
        c.settimeout(5)
        c.sendmsg([b''],[(279,3,struct.pack('I',1)),(279,2,struct.pack('I',12)+iv),(279,4,struct.pack('I',0))])
        got=c.recv(16)
        print('NIST CAVS Count=0, empty AAD and plaintext, HPS gcm-aes-ce')
        print('Linux Crypto API: '+got.hex())
        assert got==want
        print('Matches CAVS and Questa: PASS')
