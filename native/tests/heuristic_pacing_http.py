"""Test the non-installed heuristic candidate with real CPU Holos and synthetic input."""
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import secrets
import struct
import subprocess
import sys
import tempfile
import time
import wave

from https_fixture import TrustedEndpoint
from inbound_only import restrict_server

binary, assets, ort = sys.argv[1:]
live_path = "/v1/synthesize-prepared-block"
mode = "reader-prepared-v1"
voice, voice_recipe = "holos-uk", "holos-fp32-speaker84-r2"
encode = lambda obj: json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode()
sha = lambda data: hashlib.sha256(data).digest()
u32 = lambda n: struct.pack(">I", n)
def field(text):
    data = text.encode()
    return u32(len(data)) + data

def part(text, end=False):
    return dict(text=text, voice=voice, recipe=voice_recipe, sentenceEnd=end)

def request_plan(config, blocks):
    plan = b"holos-emotion-plan-input-v1\n" + u32(len(blocks))
    for block in blocks:
        transcript = b"holos-emotion-block-input-v1\n" + u32(3) + u32(block["id"]) + u32(config["baseSpeedMilli"])
        transcript += field(mode) + field(config["preparationRevision"]) + field(config["emotionRecipe"])
        transcript += u32(len(block["segments"]))
        for segment in block["segments"]:
            transcript += field(segment["text"]) + field(voice) + field(voice_recipe) + bytes([segment["sentenceEnd"]])
        plan += u32(3) + u32(block["id"]) + sha(transcript)
    return encode(dict(config={**config, "pacingInputPlanSha256":sha(plan).hex()},
                       chapters=[dict(id=3, blocks=blocks)]))

with tempfile.TemporaryDirectory(prefix="holos-heuristic-") as scratch:
    token = secrets.token_hex(32)
    tokenfile = Path(scratch) / "token"
    tokenfile.touch(mode=0o600)
    tokenfile.write_text(token)
    env = {k:v for k,v in os.environ.items() if not k.startswith("HOLOS_")}
    env.update(HOLOS_OFFLINE="1", TMPDIR=scratch)
    settings = ["--port","0","--bind","127.0.0.1","--assets",assets,"--ort-library",ort,
                "--threads","1","--token-file",str(tokenfile),"--adaptive-voices"]
    for enabled in (False, True):
        flags = ["--enable-heuristic-pacing"] if enabled else []
        proc = subprocess.Popen([binary,*settings,*flags], stdout=subprocess.PIPE, text=True,
                                env=env, preexec_fn=restrict_server)
        endpoint = None
        try:
            banner = proc.stdout.readline()
            endpoint = TrustedEndpoint(int(banner.rsplit(":",1)[1]),identity="127.0.0.1")
            def call(method,path,body=None,authorized=True):
                conn = http.client.HTTPSConnection("127.0.0.1",endpoint.port,
                                                   context=endpoint.client_context,timeout=40)
                headers = {"Content-Type":"application/json"} if body is not None else {}
                if authorized: headers["Authorization"]="Bearer "+token
                try:
                    conn.request(method,path,body,headers)
                    response=conn.getresponse()
                    return response.status,{k.lower():v for k,v in response.getheaders()},response.read()
                finally:
                    conn.close()
            def expect(code,method,path,body=None,authorized=True):
                status,headers,data=call(method,path,body,authorized)
                assert status==code,(status,code,data[:240])
                return headers,data
            def poll(path):
                deadline=time.monotonic()+60
                while time.monotonic()<deadline:
                    _,data=expect(200,"GET",path)
                    state=json.loads(data)
                    if state["state"] in ("ready","failed","cancelled"): return state
                    time.sleep(.05)
                raise AssertionError("job timeout")
            expect(401,"GET","/v1/capabilities",authorized=False)
            cap=json.loads(expect(200,"GET","/v1/capabilities")[1])
            assert "emotionPreparedBlock" not in cap
            assert ("heuristicPreparedBlock" in cap)==enabled
            assert expect(404,"GET","/v1/experiments/emotion")
            text="Ми наре́шті поба́чили со́нце!"
            dry=expect(200,"POST","/v1/synthesize",encode(dict(text=text,textMode=mode,speed=1)))[1]
            if not enabled:
                off_pcm=dry
                expect(404,"POST",live_path,b"{}")
                continue
            assert dry==off_pcm
            desc=cap["heuristicPreparedBlock"]
            assert desc["classifier"]=="none" and desc["profile"]=="heuristic-punctuation-pacing-v1"
            recipe=desc["emotionRecipe"]
            assert recipe.startswith("heuristic-punctuation-v1-") and "modelPrecision" not in desc
            config=dict(emotionPreparedBlockVersion=1,textMode=mode,preparationRevision="test-prepared",
                        emotionRecipe=recipe,baseSpeedMilli=1000)
            def play(id,segments):
                return encode({**config,"chapter":3,"block":id,"segments":segments})
            expect(401,"POST",live_path,play(2,[part(text)]),authorized=False)
            expect(422,"POST",live_path,play(2,[part("Ро́зділ 12.")]))
            expect(412,"POST",live_path,encode({**config,"chapter":3,"block":2,"segments":[part(text)],
                                              "emotionRecipe":"emotion-block-f16-v1-other"}))
            _,single=expect(200,"POST",live_path,play(2,[part(text)]))
            assert len(single)<len(dry),(len(single),len(dry))
            blocks=[dict(id=2,segments=[part("Ми відчини́ли две́рі.",True),part(text)]),
                    dict(id=7,segments=[part("Ми сі́ли бі́ля ві́кна.",True),part("Та́м ти́хо…")])]
            live=[]
            for block, speed, pause in zip(blocks,(1040,930),(160,250),strict=True):
                h,pcm=expect(200,"POST",live_path,play(block["id"],block["segments"]))
                assert h["x-holos-emotion-speed-milli"]==str(speed)
                assert h["x-holos-emotion-sentence-pause-ms"]==str(pause)
                live.append(pcm)
            job="/v1/jobs/"+secrets.token_hex(16)
            body=request_plan(config,blocks)
            first=expect(202,"PUT",job,body)[1]
            assert expect(202,"PUT",job,body)[1]==first
            expect(409,"PUT",job,body+b"\n")
            assert poll(job)["state"]=="ready"
            files={}
            for name in ("chapter.wav","chapter.wav.idx","chapter.wav.ready"):
                h,d=expect(200,"GET",job+"/chapters/3/"+name)
                assert h["x-holos-content-sha256"]==sha(d).hex()
                files[name]=d
            rows=[[int(v) for v in line.split()] for line in files["chapter.wav.idx"].splitlines()]
            pause=bytes(6240*2)
            assert rows==[[2,0,len(live[0])//2],[7,len(live[0])//2+6240,len(live[1])//2]]
            with wave.open(io.BytesIO(files["chapter.wav"])) as wav:
                assert wav.getparams()[:3]==(1,2,24000)
                assert wav.readframes(wav.getnframes())==pause.join(live)+pause
            expect(202,"DELETE",job)
            failed="/v1/jobs/"+secrets.token_hex(16)
            bad=request_plan(config,[blocks[0],dict(id=7,segments=[part("No Ukrainian speech.")])])
            expect(202,"PUT",failed,bad)
            assert poll(failed)["state"]=="failed"
            expect(409,"GET",failed+"/chapters/3/chapter.wav")
            expect(202,"DELETE",failed)
            print(json.dumps({"recipe":recipe,"dryFrames":len(dry)//2,"fasterFrames":len(single)//2,
                              "pacedBlockFrames":[len(b)//2 for b in live],"index":rows,
                              "playSavePcmExact":True,"failedChapterUnavailable":True}))
        finally:
            if endpoint: endpoint.close()
            proc.terminate()
            proc.wait(timeout=20)
