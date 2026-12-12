"""Qualify the exact same-model adaptive FlashSR profile over trusted loopback HTTPS."""
from array import array
import copy
import hashlib
import http.client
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

binary, assets, library, destination = sys.argv[1:]
out=Path(destination)
out.mkdir(parents=True,mode=0o700,exist_ok=True)
token=secrets.token_hex(32)
env={k:v for k,v in os.environ.items() if not k.startswith("HOLOS_")}
env.update(HOLOS_TOKEN=token,HOLOS_OFFLINE="1")
cmd=[binary,"--port","0","--assets",assets,"--ort-library",library,"--threads","1","--adaptive-voices","--flashsr"]
process=subprocess.Popen(cmd,env=env,preexec_fn=restrict_server,stdout=subprocess.PIPE,text=True)
end=None
mode="reader-prepared-v1"
A, B="holos-uk","holos-uk-speaker43"
base_options={"textMode":mode,"speed":1.1}
adaptive={"adaptiveVoiceVersion":1}
addon={"audioAddonVersion":1,"audioAddons":["flashsr"]}
text="Це коротке речення для перевірки українського голосу."
sha=lambda body:hashlib.sha256(body).hexdigest()
routes="/v1/synthesize"
def integer_samples(data):
    samples=array("h")
    samples.frombytes(data)
    if sys.byteorder!="little": samples.byteswap()
    return samples

try:
    assert select.select([process.stdout],[],[],60)[0]
    ready=process.stdout.readline()
    assert ready.startswith("Holos Reader Server ort-cpu listening")
    end=TrustedEndpoint(int(ready.strip().rsplit(":",1)[1]),identity="127.0.0.1")
    def request(method,path,data=None,abort=None,authorized=True):
        c=http.client.HTTPSConnection("127.0.0.1",end.port,context=end.client_context,timeout=40)
        headers={"Content-Type":"application/json"}
        if authorized: headers["Authorization"]="Bearer "+token
        body=json.dumps(data,ensure_ascii=False,separators=(",",":")).encode() if data is not None else None
        try:
            c.request(method,path,body,headers)
            r=c.getresponse()
            return r.status,{k.lower():v for k,v in r.getheaders()},r.read(abort),body
        finally:c.close()

    def expect(status,res):
        assert status==res[0],(status,res[0],res[2])
        return json.loads(res[2])
    assert expect(401,request("GET","/v1/capabilities",authorized=False))=={"error":"unauthorized"}
    cap=expect(200,request("GET","/v1/capabilities"))
    pack=cap["adaptiveVoices"]
    assert pack["version"]==cap["audioAddons"]["version"]==1
    cot,=pack["audioAddons"]
    assert cot["addons"]==["flashsr"] and cot["offlineRecipe"]!=pack["offlineRecipe"]
    def check_catalog(catalog,rate,variant,domain):
        assert catalog["voiceTransitionPauseMs"]==135
        rows=[f"holos-adaptive-offline-catalog{domain}-v1\n"]
        for voice,speaker,live,saved in zip((A,B),(84,43),catalog["live"],catalog["offline"],strict=True):
            for v in (live,saved):
                assert (v["voice"],v["sampleRate"],v["model"],v["backend"],v["channels"],v["format"],v["textModes"])==(
                    voice,rate,"holos-tts","ort-cpu",1,"pcm_s16le",[mode])
            assert re.fullmatch(fr"holos-fp32-speaker{speaker}{variant}-r[1-9][0-9]*",live["recipe"])
            assert saved["recipe"]==live["recipe"]+"-vt135"
            rows.append(f'{voice}\t{saved["recipe"]}\tholos-tts\tort-cpu\t{rate}\t1\tpcm_s16le\n')
        assert catalog["offlineRecipe"]=="adaptive-v1-"+sha("".join(rows).encode("ascii"))
        return tuple(v["recipe"] for v in catalog["live"])
    dry_a,dry_b=check_catalog(pack,24000,"","")
    wet_a,wet_b=check_catalog(cot,48000,"-flashsr-pcm16","-flashsr")
    save_a,save_b=(v["recipe"] for v in cot["offline"])
    assert [v["voice"] for v in cap["audioAddons"]["live"]]==[A]
    assert cap["audioAddons"]["live"][0]["recipe"]==wet_a and cap["live"]["recipe"]==dry_a

    def body(voice,recipe,options):
        return {**base_options,**options,"voice":voice,"recipe":recipe,"text":text}
    a48,b48=body(A,wet_a,{**adaptive,**addon}),body(B,wet_b,{**adaptive,**addon})
    for payload,code,error in [
        ({**b48,"recipe":dry_b},412,"recipe_changed"),
        ({**b48,"recipe":wet_a},412,"recipe_changed"),
        ({**b48,"adaptiveVoiceVersion":2},422,"adaptive_voice_unavailable"),
        ({**b48,"audioAddons":["flashsr","contextual-stress"]},422,"audio_addon_unavailable"),
        ({**b48,"text":"Залишилось 12."},422,"invalid_prepared_text"),
        ({**b48,"textMode":None},422,"unsupported_text_mode"),
        (body(B,wet_b,addon),422,"audio_addon_unavailable"),
    ]:
        assert expect(code,request("POST",routes,payload))=={"error":error}

    dry={}
    wet={}
    for index,(voice,plain_recipe,flash_recipe) in enumerate(((A,dry_a,wet_a),(B,dry_b,wet_b))):
        d=request("POST",routes,body(voice,plain_recipe,adaptive))
        u=request("POST",routes,body(voice,flash_recipe,{**adaptive,**addon}))
        assert d[0]==200 and u[0]==200 and d[1]["x-holos-sample-rate"]=="24000"
        h=u[1]
        assert (h["x-holos-voice"],h["x-holos-recipe"],h["x-holos-audio-addons"],h["x-holos-sample-rate"],
                h["x-holos-channels"],h["x-holos-text-mode"])==(voice,flash_recipe,"flashsr","48000","1",mode)
        dry[voice],wet[voice]=d[2],u[2]
        old,new=integer_samples(d[2]),integer_samples(u[2])
        assert len(new)==2*len(old)
        linear=[round((old[i//2]+old[min(i//2+1,len(old)-1)])/2) if i%2 else old[i//2] for i in range(len(new))]
        assert sum(abs(a-b)>3 for a,b in zip(new,linear))>len(new)//4
        ratio=math.sqrt(sum(s*s for s in new)/sum(s*s for s in linear))
        assert .80<ratio<1.20
        anchors={0,len(new)-1}
        for seam in range(48000,len(new),48000): anchors.update((seam-1,seam))
        assert max(abs(new[i]-linear[i]) for i in anchors)<=1
        with wave.open(str(out/f'live-{index}.wav'),"wb") as wf:
            wf.setparams((1,2,48000,0,"NONE","not compressed")); wf.writeframes(u[2])
    assert wet[A]!=wet[B]
    assert request("POST",routes,a48)[2]==wet[A]
    assert request("POST",routes,body(A,wet_a,addon))[2]==wet[A]
    assert request("POST",routes,{**base_options,"text":text})[2]==dry[A]

    job={"config":{**base_options,**adaptive,**addon,"recipe":cot["offlineRecipe"]},
      "chapters":[{"id":3,"blocks":[
        {"id":2,"segments":[{"text":text,"voice":A,"recipe":save_a},{"text":text,"voice":B,"recipe":save_b},
                            {"text":text,"voice":A,"recipe":save_a}]},
        {"id":7,"segments":[{"text":text,"voice":B,"recipe":save_b}]}]}]}
    digest_input="holos-adaptive-voice-plan-v1\n"+"".join(
        f"3\t{block}\t{index}\t{voice}\t{recipe}\n" for block,index,voice,recipe in (
            (2,0,A,save_a),(2,1,B,save_b),(2,2,A,save_a),(7,0,B,save_b)))
    digest=sha(digest_input.encode("ascii"))
    def key():return "/v1/jobs/"+secrets.token_hex(16)
    assert expect(412,request("PUT",key(),{**job,"config":{**job["config"],"recipe":pack["offlineRecipe"]}}))=={"error":"recipe_changed"}
    stale=copy.deepcopy(job)
    stale["chapters"][0]["blocks"][0]["segments"][1]["recipe"]=dry_b
    assert expect(412,request("PUT",key(),stale))=={"error":"recipe_changed"}
    bad=copy.deepcopy(job)
    bad["chapters"][0]["blocks"][0]["segments"][1]="Без голосу."
    assert expect(400,request("PUT",key(),bad))=={"error":"invalid_chapter"}
    k=key()
    submitted=request("PUT",k,job)
    receipt=expect(202,submitted)
    assert receipt=={"id":k.rsplit("/",1)[1],"recipe":cot["offlineRecipe"],"sampleRate":48000,
                     "requestSha256":sha(submitted[3]),"voicePlanSha256":digest,"textMode":mode,**adaptive,**addon}
    assert expect(202,request("PUT",k,job))==receipt
    changed=copy.deepcopy(job)
    changed["chapters"][0]["blocks"][0]["segments"][:2]=reversed(changed["chapters"][0]["blocks"][0]["segments"][:2])
    assert expect(409,request("PUT",k,changed))=={"error":"job_id_conflict"}
    until=time.monotonic()+40
    while time.monotonic()<until:
        progress=expect(200,request("GET",k))
        assert all(progress[n]==receipt[n] for n in receipt if n!="id") and progress["speed"]==1.1
        if progress["state"]=="ready":break
        assert progress["state"] in ("queued","rendering"),progress
        time.sleep(.05)
    else:raise AssertionError("combined chapter was not ready")
    assert expect(202,request("PUT",k,job))==receipt
    for name in ("chapter.wav","chapter.wav.idx","chapter.wav.ready"):
        res=request("GET",f"{k}/chapters/3/{name}")
        assert res[0]==200 and res[1]["x-holos-content-sha256"]==sha(res[2]) and len(res[2])==int(res[1]["content-length"])
        (out/name).write_bytes(res[2])
    fA,fB=len(wet[A])//2,len(wet[B])//2
    pause=12480
    transition=48000*135//1000
    first=2*fA+fB+2*transition
    frames=first+fB+2*pause
    with wave.open(str(out/"chapter.wav"),"rb") as wav:
        assert (wav.getframerate(),wav.getsampwidth(),wav.getnchannels(),wav.getnframes())==(48000,2,1,frames)
        gap,tail=bytes(2*transition),bytes(2*pause)
        for pcm in (wet[A],gap,wet[B],gap,wet[A],tail,wet[B],tail):
            assert wav.readframes(len(pcm)//2)==pcm
    rows=[tuple(int(x) for x in line.split("\t")) for line in (out/"chapter.wav.idx").read_text().splitlines()]
    assert rows==[(2,0,first),(7,first+pause,fB)]
    marker=dict(line.split("=",1) for line in (out/"chapter.wav.ready").read_text().splitlines())
    assert marker=={"version":"2","sampleRate":"48000","dataBytes":str(2*frames),"blockCount":"2"}
    assert request("DELETE",k)[0]==202
    print(json.dumps({"sampleRate":48000,"voices":[A,B],"liveFrames":[fA,fB,fA],
          "offlineBlockIndex":rows,"voicePlanSha256":digest,"artifactSha256":sha((out/"chapter.wav").read_bytes()),
          "sameLiveAndSavePcm":True,"sameRetry":True,"combinedRecipe":cot["offlineRecipe"]}))
finally:
    if end:end.close()
    process.terminate()
    try:process.wait(timeout=15)
    except subprocess.TimeoutExpired:process.kill();process.wait()
