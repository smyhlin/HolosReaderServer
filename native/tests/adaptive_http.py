"""Qualified FP32 HolosTTS adaptive live and offline protocol on trusted IP HTTPS."""
import copy
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import secrets
import select
import subprocess
import sys
import time
import wave
from contextlib import contextmanager
from inbound_only import restrict_server
from https_fixture import TrustedEndpoint

binary, assets, library, destination = sys.argv[1:]
output = Path(destination)
output.mkdir(mode=0o700, parents=True, exist_ok=True)
mode = "reader-prepared-v1"
text = "Це коротке речення для перевірки українського голосу."
token = secrets.token_hex(32)
sha = lambda data: hashlib.sha256(data).hexdigest()


@contextmanager
def running(adaptive):
    env = {k: v for k, v in os.environ.items() if not k.startswith("HOLOS_")}
    env.update(HOLOS_OFFLINE="1", HOLOS_TOKEN=token)
    args = [binary, "--port", "0", "--assets", assets, "--ort-library", library, "--threads", "1"]
    if adaptive:
        args += ["--adaptive-voices"]
    proc = subprocess.Popen(args, env=env, preexec_fn=restrict_server, stdout=subprocess.PIPE, text=True)
    try:
        assert select.select([proc.stdout], [], [], 45)[0], "gateway readiness timed out"
        ready = proc.stdout.readline().strip()
        assert ready.startswith("Holos Reader Server ort-cpu listening"), ready
        endpoint = TrustedEndpoint(int(ready.rsplit(":",1)[1]), identity="127.0.0.1")
        def request(method, path, obj=None, auth=True, abort=None):
            route = http.client.HTTPSConnection("127.0.0.1",endpoint.port,context=endpoint.client_context,timeout=30)
            headers = {"Content-Type":"application/json"}
            if auth:
                headers["Authorization"]="Bearer "+token
            try:
                raw = json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode() if obj is not None else None
                route.request(method,path,raw,headers)
                r=route.getresponse()
                data=r.read() if abort is None else r.read(abort)
                return r.status, {k.lower():v for k,v in r.getheaders()}, data, raw
            finally:
                route.close()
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


def get_json(reply, status):
    actual, _, raw, _ = reply
    value=json.loads(raw)
    assert actual==status, (actual,value)
    return value


def payload(voice, recipe):
    return {"text":text, "speed":1.1, "textMode":mode, "adaptiveVoiceVersion":1,
            "voice":voice, "recipe":recipe}


A, B = "holos-uk", "holos-uk-speaker43"
rA, rB = "holos-fp32-speaker84-r2", "holos-fp32-speaker43-r2"
with running(False) as request:
    base=get_json(request("GET","/v1/capabilities"),200)
    assert "adaptiveVoices" not in base
    assert base["live"]["voice"]==A and base["live"]["recipe"]==rA
    assert get_json(request("POST","/v1/synthesize",payload(A,rA)),422)=={"error":"adaptive_voice_unavailable"}
    assert request("POST","/v1/synthesize",{"text":text,"textMode":mode})[0]==200

with running(True) as request:
    assert get_json(request("GET","/v1/capabilities",auth=False),401)=={"error":"unauthorized"}
    cap=get_json(request("GET","/v1/capabilities"),200)
    assert {k:cap[k] for k in ("live","offline")}=={k:base[k] for k in ("live","offline")}
    adaptive=cap["adaptiveVoices"]
    assert adaptive["version"]==1 and adaptive["offlineRecipe"].startswith("adaptive-v1-")
    for catalog in (adaptive["live"],adaptive["offline"]):
        assert [(v["voice"],v["recipe"]) for v in catalog]==[(A,rA),(B,rB)]
        assert all((v["sampleRate"],v["channels"],v["format"],v["model"],v["backend"],v["textModes"])==
                   (24000,1,"pcm_s16le","holos-tts","ort-cpu",[mode]) for v in catalog)
    route="/v1/synthesize"
    assert get_json(request("POST",route,payload("unknown-preset",rA)),422)=={"error":"adaptive_voice_unavailable"}
    assert get_json(request("POST",route,payload("bad\nid",rA)),400)=={"error":"invalid_synthesis_request"}
    assert get_json(request("POST",route,payload(A,rB)),412)=={"error":"recipe_changed"}
    assert get_json(request("POST",route,{**payload(A,rA),"adaptiveVoiceVersion":2}),422)=={"error":"adaptive_voice_unavailable"}
    assert get_json(request("POST",route,{**payload(A,rA),"text":"Було 12."}),422)=={"error":"invalid_prepared_text"}
    assert get_json(request("POST",route,{k:v for k,v in payload(A,rA).items() if k!="textMode"}),422)=={"error":"unsupported_text_mode"}
    assert request("POST",route,{"text":text,"textMode":mode,"speed":1.1})[0]==200
    live=[]
    for voice, recipe in ((A,rA),(B,rB),(A,rA)):
        status, headers, pcm, _=request("POST",route,payload(voice,recipe))
        assert status==200 and len(pcm)>1000 and len(pcm)%2==0
        assert (headers["x-holos-voice"],headers["x-holos-recipe"],headers["x-holos-text-mode"],
                headers["x-holos-sample-rate"],headers["x-holos-channels"])==(voice,recipe,mode,"24000","1")
        live.append(pcm)
    assert live[0]==live[2] and live[0]!=live[1], "pinned A/B/A controls did not resolve distinct presets"
    # Closing a new A request mid-stream must not spill its PCM into the next B stream.
    status,h,partial,_=request("POST",route,{**payload(A,rA),"text":text*4},abort=64)
    assert status==200 and h["x-holos-voice"]==A and len(partial)==64
    deadline=time.monotonic()+10
    while time.monotonic()<deadline:
        result=request("POST",route,payload(B,rB))
        if result[0]==200: break
        assert result[0]==503
        time.sleep(.04)
    else: raise AssertionError("next voice was blocked after live cancellation")
    assert result[1]["x-holos-voice"]==B and result[2]==live[1]
    for idx, pcm in enumerate(live):
        with wave.open(str(output/f"live-{idx}.wav"),"wb") as f:
            f.setparams((1,2,24000,0,"NONE","not compressed"))
            f.writeframes(pcm)

    def segment(voice,recipe,phrase=text):
        return {"text":phrase,"voice":voice,"recipe":recipe}

    def digest(plan):
        rows=["holos-adaptive-voice-plan-v1\n"]
        for chap in plan["chapters"]:
            for block in chap["blocks"]:
                for idx,item in enumerate(block["segments"]):
                    rows.append(f'{chap["id"]}\t{block["id"]}\t{idx}\t{item["voice"]}\t{item["recipe"]}\n')
        return sha("".join(rows).encode("ascii"))

    job={"config":{"speed":1.1,"textMode":mode,"recipe":adaptive["offlineRecipe"],"adaptiveVoiceVersion":1},
         "chapters":[{"id":3,"blocks":[{"id":2,"segments":[segment(A,rA),segment(B,rB),segment(A,rA)]},
                                       {"id":7,"segments":[segment(B,rB)]}]}]}
    assert digest(job)=="0eecc9d83d504967464f0a112a772f732c97ccd091f898880337a339f9328f8f"
    changed=copy.deepcopy(job)
    changed["chapters"][0]["blocks"][0]["segments"][0],changed["chapters"][0]["blocks"][0]["segments"][1]=(
        changed["chapters"][0]["blocks"][0]["segments"][1],changed["chapters"][0]["blocks"][0]["segments"][0])
    assert digest(changed)!=digest(job)
    changed_text=copy.deepcopy(job)
    changed_text["chapters"][0]["blocks"][0]["segments"][0]["text"]="Змінений текст."
    assert digest(changed_text)==digest(job)
    def job_path(): return "/v1/jobs/"+secrets.token_hex(16)
    def wait_job(path, expected):
        deadline=time.monotonic()+30
        while time.monotonic()<deadline:
            current=get_json(request("GET",path),200)
            if current["state"]==expected: return current
            assert current["state"] in ("queued","rendering"), current
            time.sleep(.04)
        raise AssertionError("job did not reach expected state")

    bad=copy.deepcopy(job)
    bad["chapters"][0]["blocks"][0]["segments"][1]["voice"]="unknown"
    assert get_json(request("PUT",job_path(),bad),422)=={"error":"adaptive_voice_unavailable"}
    bad=copy.deepcopy(job)
    bad["chapters"][0]["blocks"][0]["segments"][1]["recipe"]=rA
    assert get_json(request("PUT",job_path(),bad),412)=={"error":"recipe_changed"}
    bad=copy.deepcopy(job)
    bad["config"]["recipe"]=rA
    assert get_json(request("PUT",job_path(),bad),412)=={"error":"recipe_changed"}
    bad=copy.deepcopy(job)
    bad["chapters"][0]["blocks"][0]["segments"]=[text]
    assert get_json(request("PUT",job_path(),bad),400)=={"error":"invalid_chapter"}
    assert request("POST","/v1/jobs",job)[0]==400

    path=job_path()
    accepted=request("PUT",path,job)
    receipt=get_json(accepted,202)
    assert receipt=={"id":path.rsplit("/",1)[-1],"recipe":adaptive["offlineRecipe"],"textMode":mode,
                    "adaptiveVoiceVersion":1,"voicePlanSha256":digest(job),"requestSha256":sha(accepted[-1])}
    assert get_json(request("PUT",path,job),202)==receipt
    assert get_json(request("PUT",path,changed),409)=={"error":"job_id_conflict"}
    assert get_json(request("PUT",path,changed_text),409)=={"error":"job_id_conflict"}
    status=wait_job(path,"ready")
    assert all(status[k]==receipt[k] for k in ("recipe","requestSha256","textMode","adaptiveVoiceVersion","voicePlanSha256"))
    assert status["speed"]==1.1 and status["totalBlocks"]==status["completedBlocks"]==2
    saved={}
    for name in ("chapter.wav","chapter.wav.idx","chapter.wav.ready"):
        status,h,data,_=request("GET",path+"/chapters/3/"+name)
        assert status==200 and int(h["content-length"])==len(data) and h["x-holos-content-sha256"]==sha(data)
        saved[name]=data
        (output/name).write_bytes(data)
    rows=[tuple(int(v) for v in row.split("\t")) for row in saved["chapter.wav.idx"].decode().splitlines()]
    a,b=len(live[0])//2,len(live[1])//2
    pause=6240
    assert rows==[(2,0,2*a+b),(7,2*a+b+pause,b)],rows
    with wave.open(io.BytesIO(saved["chapter.wav"]),"rb") as f:
        assert (f.getframerate(),f.getnchannels(),f.getsampwidth(),f.getnframes())==(24000,1,2,2*a+2*b+2*pause)
        pcm=f.readframes(f.getnframes())
    skips=[0,a,a+b,2*a+b+pause]
    segments=[pcm[2*idx:2*(idx+n)] for idx,n in zip(skips,(a,b,a,b))]
    assert segments==[live[0],live[1],live[0],live[1]], "offline voice order differs from independent pinned live controls"
    assert pcm[2*(2*a+b):2*(2*a+b+pause)] == bytes(2*pause)
    assert pcm[-2*pause:] == bytes(2*pause)
    assert request("DELETE",path)[0]==202

    # A previously synthesized segment must not cause publication if the next
    # voice produces no speech; a partial WAV/cache is never offered.
    empty=copy.deepcopy(job)
    empty["chapters"][0]["blocks"][0]["segments"][1]["text"]="No Ukrainian speech here."
    path=job_path()
    get_json(request("PUT",path,empty),202)
    assert wait_job(path,"failed")["failureCode"]=="no_speech"
    assert get_json(request("GET",path+"/chapters/3/chapter.wav"),409)=={"error":"chapter_unavailable"}
    assert request("DELETE",path)[0]==202

    long_job=copy.deepcopy(job)
    long_job["chapters"][0]["blocks"][0]["segments"][1]["text"]=" ".join([text]*8)
    path=job_path()
    get_json(request("PUT",path,long_job),202)
    wait_job(path,"rendering")
    assert request("DELETE",path)[0]==202
    deadline=time.monotonic()+10
    while time.monotonic()<deadline:
        result=request("GET",path)
        if result[0]==404 or json.loads(result[2])["state"]=="cancelled": break
        assert result[0]==200 and json.loads(result[2])["state"]=="rendering"
        time.sleep(.04)
    else: raise AssertionError("adaptive cancellation did not terminate")
    assert request("GET",path+"/chapters/3/chapter.wav")[0] in (404,409)
    assert request("DELETE",path)[0] in (202,404)

    print(json.dumps({"voiceIds":[A,B], "nativeRecipes":[rA,rB], "sampleRate":24000,
                      "liveFrames":[len(v)//2 for v in live], "offlineBlockIndex":rows,
                      "orderedPlanSha256":digest(job), "audioIdentityMatches":[
                          segments[i]==live[i%2] for i in range(len(segments))]}))
