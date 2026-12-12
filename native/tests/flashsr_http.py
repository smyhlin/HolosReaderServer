"""Exercise the pinned FlashSR C++ live and keyed offline profile over trusted IP TLS."""
from array import array
from contextlib import contextmanager
import copy
import hashlib
import http.client
import io
import json
import math
import os
from pathlib import Path
import re
import secrets
import select
import subprocess
import sys
import time
import wave
from https_fixture import TrustedEndpoint
from inbound_only import restrict_server

binary, assets, library, out = sys.argv[1:5]
reference_wav = Path(sys.argv[5]) if len(sys.argv)==6 else None
output = Path(out)
output.mkdir(mode=0o700, parents=True, exist_ok=True)
mode = "reader-prepared-v1"
text = "Це коротке речення для перевірки українського голосу."
token = secrets.token_hex(32)
voice = "holos-uk"
options = {"audioAddonVersion":1,"audioAddons":["flashsr"],"textMode":mode}


def sha(data):
    return hashlib.sha256(data).hexdigest()


@contextmanager
def running(flash=True, offline=True, adaptive=True, model_assets=assets, cli=()):
    env={k:v for k,v in os.environ.items() if not k.startswith("HOLOS_")}
    env.update(HOLOS_OFFLINE="1" if offline else "0", HOLOS_TOKEN=token)
    args=[binary,"--port","0","--assets",model_assets,"--ort-library",library,"--threads","1",*cli]
    if flash: args+=["--flashsr"]
    if adaptive: args+=["--adaptive-voices"]
    proc=subprocess.Popen(args,env=env,preexec_fn=restrict_server,stdout=subprocess.PIPE,text=True)
    try:
        assert select.select([proc.stdout],[],[],45)[0], "gateway readiness timed out"
        ready=proc.stdout.readline().strip()
        assert ready.startswith("Holos Reader Server ort-cpu listening"), ready
        endpoint=TrustedEndpoint(int(ready.rsplit(":",1)[1]),identity="127.0.0.1")
        def request(method,path,obj=None,auth=True,abort=None):
            c=http.client.HTTPSConnection("127.0.0.1",endpoint.port,context=endpoint.client_context,timeout=30)
            headers={"Content-Type":"application/json"}
            if auth: headers["Authorization"]="Bearer "+token
            try:
                raw=json.dumps(obj,ensure_ascii=False,separators=(",",":")).encode() if obj is not None else None
                c.request(method,path,raw,headers)
                reply=c.getresponse()
                return reply.status,{k.lower():v for k,v in reply.getheaders()},reply.read(abort),raw
            finally: c.close()
        try:
            yield request
        finally:
            endpoint.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def info(result,code):
    status,_,data,_=result
    value=json.loads(data)
    assert status==code,(status,value)
    return value


def samples(raw):
    pcm=array("h")
    pcm.frombytes(raw)
    if sys.byteorder!="little": pcm.byteswap()
    return pcm


def rms(pcm):
    return math.sqrt(sum(x*x for x in pcm)/len(pcm))


def wav_control(path,pcm,rate):
    with wave.open(str(path),"wb") as f:
        f.setparams((1,2,rate,0,"NONE","not compressed"))
        f.writeframes(pcm)


route="/v1/synthesize"
def plain(phrase):
    return {"text":phrase,"speed":1.1,"textMode":mode}
def flash(phrase):
    return {**plain(phrase),**options,"voice":voice}

with running(flash=False,offline=False,adaptive=False) as request:
    defaults=info(request("GET","/v1/capabilities"),200)
    assert "audioAddons" not in defaults and "adaptiveVoices" not in defaults
    assert info(request("POST",route,flash(text)),422)=={"error":"audio_addon_unavailable"}
    status,headers,base,_=request("POST",route,plain(text))
    assert status==200 and headers["x-holos-sample-rate"]=="24000"
    if reference_wav:
        with wave.open(str(reference_wav),"rb") as previous:
            assert previous.getframerate()==24000 and previous.readframes(previous.getnframes())==base

with running(adaptive=False) as request:
    assert info(request("GET","/v1/capabilities",auth=False),401)=={"error":"unauthorized"}
    cap=info(request("GET","/v1/capabilities"),200)
    assert cap["live"]==defaults["live"]
    assert cap["offline"]["sampleRate"]==24000
    assert "adaptiveVoices" not in cap
    addons=cap["audioAddons"]
    assert addons["version"]==1
    live,=addons["live"]
    offline,=addons["offline"]
    recipe=live["recipe"]
    assert re.fullmatch(r"holos-fp32-speaker84-flashsr-pcm16-r[1-9][0-9]*",recipe)
    options["recipe"]=recipe
    profile={"voice":voice,"recipe":recipe,"sampleRate":48000,"backend":"ort-cpu","channels":1,
             "format":"pcm_s16le","textModes":[mode],"model":"holos-tts","addons":["flashsr"]}
    for descriptor in (live,offline):
        assert {k:descriptor[k] for k in profile}==profile
    for delta,code,error in [
        ({"audioAddons":["emotion-pacing"]},422,"audio_addon_unavailable"),
        ({"audioAddons":["flashsr","flashsr"]},422,"audio_addon_unavailable"),
        ({"audioAddonVersion":2},422,"audio_addon_unavailable"),
        ({"audioAddonVersion":1.0},422,"audio_addon_unavailable"),
        ({"voice":"holos-uk-speaker43"},422,"audio_addon_unavailable"),
        ({"recipe":cap["live"]["recipe"]},412,"recipe_changed"),
        ({"textMode":None},422,"unsupported_text_mode"),
        ({"text":"Число 12."},422,"invalid_prepared_text"),
        ({"adaptiveVoiceVersion":1},422,"audio_addon_unavailable"),
    ]:
        assert info(request("POST",route,{**flash(text),**delta}),code)=={"error":error}
    status,head,base_again,_=request("POST",route,plain(text))
    assert status==200 and head["x-holos-sample-rate"]=="24000" and base_again==base
    assert "x-holos-audio-addons" not in head
    other="А це другий підготовлений уривок."
    controls=[]
    for phrase in (text,other):
        status,head,pcm,_=request("POST",route,flash(phrase))
        assert status==200 and len(pcm)>1000 and len(pcm)%2==0
        assert (head["x-holos-sample-rate"],head["x-holos-channels"],head["x-holos-voice"],
                head["x-holos-audio-addons"],head["x-holos-recipe"],head["x-holos-text-mode"])==(
                "48000","1",voice,"flashsr",recipe,mode)
        controls.append(pcm)
    old,new=samples(base),samples(controls[0])
    assert len(new)==2*len(old)
    dry=[round((old[i//2]+old[min(i//2+1,len(old)-1)])/2) if i%2 else old[i//2] for i in range(len(new))]
    altered=sum(abs(a-b)>3 for a,b in zip(new,dry))
    assert altered>len(new)//4, "this is not just dry interpolation"
    assert 0.80 < rms(new)/rms(dry) < 1.20, "unexpected gain shift"
    # At the join edges the wet weight is zero and duration must not drift.
    edges={0,len(new)-1}
    for edge in range(48000,len(new),48000): edges.update((edge-1,edge))
    assert max(abs(new[i]-dry[i]) for i in edges)<=1, "FlashSR window join lost its dry anchor"
    wav_control(output/"legacy-24k.wav",base,24000)
    wav_control(output/"flashsr-48k.wav",controls[0],48000)

    job={"config":{**options,"speed":1.1},
         "chapters":[{"id":3,"blocks":[{"id":2,"segments":[text,other]},{"id":7,"text":text}]}]}
    def path(): return "/v1/jobs/"+secrets.token_hex(16)
    for delta,code,error in [
        ({"audioAddons":["contextual-stress","flashsr"]},422,"audio_addon_unavailable"),
        ({"audioAddonVersion":0},422,"audio_addon_unavailable"),
        ({"recipe":cap["offline"]["recipe"]},412,"recipe_changed"),
        ({"textMode":None},422,"unsupported_text_mode"),
        ({"adaptiveVoiceVersion":1},422,"audio_addon_unavailable"),
    ]:
        assert info(request("PUT",path(),{**job,"config":{**job["config"],**delta}}),code)=={"error":error}
    assert info(request("POST","/v1/jobs",job),400)=={"error":"invalid_chapter"}
    key=path()
    accepted=request("PUT",key,job)
    receipt=info(accepted,202)
    assert receipt=={"id":key.rsplit("/",1)[1],"requestSha256":sha(accepted[-1]),"sampleRate":48000,**options}
    assert info(request("PUT",key,job),202)==receipt
    changed=copy.deepcopy(job)
    changed["config"]["audioAddons"]=[]
    assert info(request("PUT",key,changed),409)=={"error":"job_id_conflict"}
    deadline=time.monotonic()+30
    while time.monotonic()<deadline:
        status=info(request("GET",key),200)
        if status["state"]=="ready": break
        assert status["state"] in ("queued","rendering"),status
        time.sleep(.05)
    else: raise AssertionError("FlashSR chapter did not finish")
    assert status["speed"]==1.1 and all(status[k]==v for k,v in receipt.items() if k!="id")
    artifacts={}
    for name in ("chapter.wav","chapter.wav.idx","chapter.wav.ready"):
        code,head,data,_=request("GET",f"{key}/chapters/3/{name}")
        assert code==200 and head["x-holos-content-sha256"]==sha(data) and len(data)==int(head["content-length"])
        artifacts[name]=data
        (output/name).write_bytes(data)
    pause=12480
    first=len(controls[0]+controls[1])//2
    second=len(controls[0])//2
    rows=[tuple(map(int,line.split("\t"))) for line in artifacts["chapter.wav.idx"].decode().splitlines()]
    assert rows==[(2,0,first),(7,first+pause,second)]
    marker=dict(line.split("=",1) for line in artifacts["chapter.wav.ready"].decode().splitlines())
    assert marker=={"version":"2","sampleRate":"48000","dataBytes":str(2*(first+second+2*pause)),"blockCount":"2"}
    with wave.open(io.BytesIO(artifacts["chapter.wav"]),"rb") as saved:
        assert (saved.getframerate(),saved.getnchannels(),saved.getsampwidth())==(48000,1,2)
        assert saved.readframes(saved.getnframes())==controls[0]+controls[1]+bytes(2*pause)+controls[0]+bytes(2*pause)
    assert request("DELETE",key)[0]==202
    status,head,partial,_=request("POST",route,flash(" ".join([text]*4)),abort=64)
    assert status==200 and len(partial)==64 and head["x-holos-audio-addons"]=="flashsr"
    deadline=time.monotonic()+10
    while time.monotonic()<deadline:
        res=request("POST",route,plain(text))
        if res[0]==200: break
        assert res[0]==503
        time.sleep(.04)
    else: raise AssertionError("live FlashSR cancellation did not release slot")
    assert res[2]==base

    print(json.dumps({"sourceFrames":len(old),"flashFrames":len(new),"rmsRatio":round(rms(new)/rms(dry),5),
                      "wetChangedFrames":altered,"maximumDryAnchorDelta":max(abs(new[i]-dry[i]) for i in edges),
                      "chapterIndex":rows,"legacyUnchanged":True,"savedVsLiveExact":True}))
