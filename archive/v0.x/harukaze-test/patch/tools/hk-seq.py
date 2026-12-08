import socket, struct, sys, time

HOST, PORT = '127.0.0.1', 9123
KEYS = {'U':0xd2,'D':0xd3,'L':0xd5,'B':0xd5,'R':0xd4,'S':0xd4,'F':0xd1}

def frame(key, val):
    body = bytes.fromhex('100003010100') + struct.pack('<HII', 8, key, val)
    return bytes.fromhex('fe5aaaa5') + body + bytes([(~sum(body))&0xff]) + bytes.fromhex('a5555a')

def send_key(s, key, hold=0.15):
    s.sendall(frame(KEYS[key],1))
    time.sleep(hold)
    s.sendall(frame(KEYS[key],3))
    time.sleep(1.55)

seq = sys.argv[1].replace(',',' ')
s = socket.create_connection((HOST,PORT),5)
s.settimeout(0.2)
print('sending:', seq, flush=True)
for k in seq.split():
    if k not in KEYS: print('skip',k,flush=True); continue
    print(f'-- {k} --', flush=True)
    try:
        s.sendall(frame(KEYS[k],1))
    except Exception as e:
        print('send err',e,flush=True); break
    time.sleep(0.15)
    try:
        s.sendall(frame(KEYS[k],3))
    except Exception as e:
        print('send err',e,flush=True); break
    time.sleep(1.55)
s.close()
print('done',flush=True)
