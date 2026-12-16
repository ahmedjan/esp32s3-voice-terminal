import serial, time
s = serial.Serial('COM6', 115200, timeout=1)
s.dtr=False; s.rts=False; time.sleep(0.2)
s.rts=True; time.sleep(0.1); s.rts=False
time.sleep(0.3)
f=open('wake_log.txt','w',encoding='utf-8')
end=time.time()+150
print("capturing 150s...", flush=True)
while time.time()<end:
    line=s.readline()
    if line:
        t=line.decode('utf-8','replace').rstrip()
        if t:
            f.write(t+"\n"); f.flush()
            if any(k in t for k in ['WAKE','BARGE','Wake','TIMING','ASR Result','LLM Response','Recorded','Interaction End','System Ready','Error','ERROR']):
                print(t, flush=True)
f.close(); s.close()
print("done", flush=True)
