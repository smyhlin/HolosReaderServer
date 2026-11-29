"""Authenticated, bounded local HTTPS test for the non-installed Emotion lab binary."""
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import secrets
import select
import struct
import subprocess
import sys
import tempfile
import time
import wave
from https_fixture import TrustedEndpoint
from inbound_only import restrict_server

binary, normal, directory, library, graph, tokenizer, dest=sys.argv[1:]
out=Path(dest)
out.mkdir(mode=0o700)
EL="/v1/synthesize-prepared-block"
DIS="/v1/experiments/emotion"
OLD="/v1/synthesize"
MODE="reader-prepared-v1"
A,B="holos-uk","holos-uk-speaker43"
RA,RB="holos-fp32-speaker84-r2","holos-fp32-speaker43-r2"
FLA,FLB="holos-fp32-speaker84-flashsr-pcm16-r1","holos-fp32-speaker43-flashsr-pcm16-r1"
PROFILE="emotion-block-f16-v1-5e61fbb86f73b11f2093cbcbe915df886906a541908fd1c6f644b1abc305d733"
PART0="Мені́ було́ ду́же стра́шно."
PART1="Я пові́льно відчини́в две́рі."
PART2="Там ніхто́ не говори́в."
PART3="Я таки́й ра́дий, що ти прийшо́в!"
# Prepared spelling is already settled on Reader; this must not mutate in transit.
PART4="Наре́шті поба́чили со́нце. У дру́гому ро́ці."
ORDER=("chapter.wav","chapter.wav.idx","chapter.wav.ready")
sha=lambda data:hashlib.sha256(data).hexdigest()
be=lambda n:struct.pack(">I",n)
ascii=lambda s:s.encode("ascii")
binary_hash=lambda x:bytes.fromhex(x)
def frame(s):
    a=s.encode("utf-8")
    return be(len(a))+a
def encoded(s):
    return json.dumps(s,ensure_ascii=False,separators=(",",":")).encode("utf-8")
def segment(text,primary,end=False):
    return {"text":text,"voice":A if primary else B,"recipe":RA if primary else RB,"sentenceEnd":end}
def block(chapter,id,segments):
    return {"emotionPreparedBlockVersion":1,"textMode":MODE,"preparationRevision":"reader-prepared-test-r1",
            "emotionRecipe":PROFILE,"baseSpeedMilli":1150,"chapter":chapter,"block":id,"segments":segments}
blocks=[block(0,7,[segment(PART0,True,True),segment(PART1,False),segment(PART2,True)]),
        block(2,8,[segment(PART3,False,True),segment(PART4,True)])]
def block_hash(b):
    stream=ascii("holos-emotion-block-input-v1\n")+be(b["chapter"])+be(b["block"])+be(b["baseSpeedMilli"])
    stream+=frame(MODE)+frame(b["preparationRevision"])+frame(PROFILE)+be(len(b["segments"]))
    for p in b["segments"]:
        stream+=frame(p["text"])+frame(p["voice"])+frame(p["recipe"])+bytes([int(p["sentenceEnd"])])
    return sha(stream)
def ordered(domain,blocks,hashes):
    return sha(ascii(domain)+be(len(blocks))+b"".join(
        be(b["chapter"])+be(b["block"])+binary_hash(h) for b,h in zip(blocks,hashes)))
def joined_hash(b):
    return sha(" ".join(p["text"] for p in b["segments"]).encode())
def decision_hash(inp,join,speed,pause):
    return sha(ascii("holos-emotion-block-decision-v1\n")+binary_hash(inp)+binary_hash(join)+be(speed)+be(pause)+be(24000))
def request_plan(blocks):
    ipc=ordered("holos-emotion-plan-input-v1\n",blocks,[block_hash(b) for b in blocks])
    conf={k:v for k,v in blocks[0].items() if k not in ("chapter","block","segments")}
    return ipc,encoded({"config":dict(conf,pacingInputPlanSha256=ipc),"chapters":[
        {"id":part["chapter"],"blocks":[{"id":part["block"],"segments":part["segments"]}]} for part in blocks
    ]})
with tempfile.TemporaryDirectory(prefix="holos-lab-token-") as secret_dir:
    token=secrets.token_hex(32)
    tokenpath=Path(secret_dir)/"auth"
    tokenpath.write_text(token)
    tokenpath.chmod(0o600)
    e={k:v for k,v in os.environ.items() if not k.startswith("HOLOS_")}
    e["HOLOS_OFFLINE"]="1"
    standard=["--port","0","--bind","127.0.0.1","--assets",directory,"--ort-library",library,"--threads","1",
              "--token-file",str(tokenpath),"--adaptive-voices","--flashsr"]
    flags=["--emotion-f16-graph",graph,"--emotion-tokenizer",tokenizer]
    for checked in ([normal,*standard,*flags],[binary,*standard,"--bind","0.0.0.0",*flags],
                    [binary,*standard,"--emotion-f16-graph",graph]):
        reject=subprocess.run(checked,env=e,preexec_fn=restrict_server,stdout=subprocess.PIPE,stderr=subprocess.PIPE,timeout=5)
        assert reject.returncode!=0 and not reject.stdout
    proc=subprocess.Popen([binary,*standard,*flags],env=e,text=True,stdout=subprocess.PIPE,preexec_fn=restrict_server)
    endpoint=None
    def request(method,path,body=None,auth=True,abort=None):
        c=http.client.HTTPSConnection("127.0.0.1",endpoint.port,context=endpoint.client_context,timeout=35)
        headers={"Content-Type":"application/json"} if body is not None else {}
        if auth: headers["Authorization"]="Bearer "+token
        start=time.monotonic()
        try:
            c.request(method,path,body,headers)
            r=c.getresponse()
            headers={k.lower():v for k,v in r.getheaders()}
            first=r.read(2) if headers.get("content-type")=="audio/pcm" and r.status==200 else b""
            latency=round((time.monotonic()-start)*1000,3)
            remain=None if abort is None else abort-len(first)
            return r.status,headers,first+r.read(remain),latency
        finally:c.close()
    def expect(status,reply):
        assert reply[0]==status,(status,reply[0],reply[2][:512])
        return json.loads(reply[2])
    def wait_terminal(id):
        deadline=time.monotonic()+45
        while time.monotonic()<deadline:
            state=expect(200,request("GET",id))
            if state["state"] in {"ready","failed","cancelled"}: return state
            assert "emotionBlockDecisions" not in state and not any(c["ready"] for c in state["chapters"])
            time.sleep(0.08)
        raise AssertionError("paced job timeout")
    def starts():
        assert select.select([proc.stdout],[],[],65)[0],"startup timeout"
        line=proc.stdout.readline()
        assert line.startswith("Holos Reader Server ort-cpu listening on 127.0.0.1:"),"failed to start lab loopback"
        return TrustedEndpoint(int(line.rsplit(":",1)[1]),identity="127.0.0.1")
    try:
        endpoint=starts()
        assert expect(401,request("GET",DIS,auth=False))=={"error":"unauthorized"}
        assert expect(401,request("POST",EL,encoded(blocks[0]),auth=False))=={"error":"unauthorized"}
        scope=expect(200,request("GET",DIS))
        assert (scope["experimental"],scope["emotionRecipe"],scope["maxTokensIncludingSpecials"],
                scope["maxReadyReceiptBytes"],scope["sampleRate"])==(True,PROFILE,128,65536,24000)
        oldcap=expect(200,request("GET","/v1/capabilities"))
        assert not any("emotion" in k.lower() for k in oldcap)
        for b,status in [
            (dict(blocks[0],emotionRecipe="outdated"),412),
            (dict(blocks[0],baseSpeedMilli=1150.0),422),
            (dict(blocks[0],textMode=None),422),
            (dict(blocks[0],segments=[segment("У 2026 році.",True)]),422),
            (dict(blocks[0],segments=[segment(PART0,True,True)]),422),
            (dict(blocks[0],segments=[segment("Україна "*130+"Україна",True)]),422),
            (dict(blocks[0],segments=[dict(segment(PART0,False),recipe=RA)]),422),
            (dict(blocks[0],audioAddons=["flashsr"]),422),
        ]: expect(status,request("POST",EL,encoded(b)))
        expect(422,request("POST",EL,encoded(blocks[0])[:-1]+b',"block":7}'))
        expect(413,request("POST",EL,bytes(16385)))
        assert request("POST",OLD,encoded(blocks[0]))[0]!=200
        live=[]
        for b in blocks:
            raw=encoded(b)
            status,h,data,ttfa=request("POST",EL,raw)
            assert status==200 and len(data)>1000 and (h["x-holos-sample-rate"],h["x-holos-text-mode"])==("24000",MODE)
            assert h["x-holos-request-sha256"]==sha(raw)
            assert h["x-holos-emotion-recipe"]==PROFILE and h["x-holos-emotion-version"]=="1"
            inp,join,speed,pause=map(h.__getitem__,("x-holos-emotion-block-input-sha256","x-holos-emotion-joined-text-sha256",
                            "x-holos-emotion-speed-milli","x-holos-emotion-sentence-pause-ms"))
            assert inp==block_hash(b) and join==joined_hash(b)
            decision=decision_hash(inp,join,int(speed),int(pause))
            assert decision==h["x-holos-emotion-block-decision-sha256"]
            live.append((data,{"chapter":b["chapter"],"block":b["block"],"blockInputSha256":inp,"joinedTextSha256":join,
                               "blockDecisionSha256":decision,"effectiveSpeedMilli":int(speed),"sentencePauseMs":int(pause)},
                         ttfa,sha(raw)))
        # Abort transport while the new renderer is actively sending prepared PCM.
        long=encoded(block(5,0,[segment(PART0+" "+PART1+" "+PART2,True,True),segment(PART1+" "+PART2,False,True),
                              segment(PART3+" "+PART4,True,True),segment(PART0+" "+PART2,False,False)]))
        close=request("POST",EL,long,abort=1024)
        assert close[0]==200 and len(close[2])==1024
        release_before=time.monotonic()
        busy=0
        while time.monotonic()-release_before<4:
            trial=request("POST",EL,encoded(blocks[0]))
            if trial[0]==200: break
            assert trial[0]==503
            busy+=1
            time.sleep(0.04)
        else: raise AssertionError("canceled stream retained live slot")
        exact_after_cancel=trial[2]==live[0][0]
        assert exact_after_cancel
        release_ms=round((time.monotonic()-release_before)*1000,3)

        ipc,body=request_plan(blocks)
        aid="/v1/jobs/"+secrets.token_hex(16)
        receipts=expect(202,request("PUT",aid,body))
        assert receipts==expect(202,request("PUT",aid,body))
        assert receipts["requestSha256"]==sha(body) and receipts["pacingInputPlanSha256"]==ipc
        assert "pacingPlanSha256" not in receipts and "emotionBlockDecisions" not in receipts
        expect(409,request("PUT",aid,body+b"\n"))
        expect(409,request("GET",aid+"/chapters/0/chapter.wav"))
        bad=json.loads(body);bad["config"]["pacingInputPlanSha256"]="0"*64
        expect(422,request("PUT","/v1/jobs/"+secrets.token_hex(16),encoded(bad)))
        state=wait_terminal(aid)
        assert state["state"]=="ready" and state["emotionBlockDecisions"]==[r[1] for r in live]
        assert state["requestSha256"]==sha(body) and state["pacingInputPlanSha256"]==ipc
        paced=ordered("holos-emotion-plan-decisions-v1\n",blocks,[r[1]["blockDecisionSha256"] for r in live])
        assert paced==state["pacingPlanSha256"]
        chapter_hashes=[]
        for b,r,chapter in zip(blocks,live,state["emotionChapterReceipts"]):
            assert chapter["chapter"]==b["chapter"] and chapter["sampleRate"]==24000
            ads=ascii("holos-emotion-chapter-artifact-v1\n")+be(b["chapter"])+be(24000)+be(3)
            files={}
            for name,entry in zip(ORDER,chapter["artifacts"]):
                status,h,data,unused=request("GET",aid+f"/chapters/{b['chapter']}/"+name)
                assert status==200 and entry["name"]==name and entry["bytes"]==len(data)
                assert h["x-holos-content-sha256"]==entry["sha256"]==sha(data)
                ads+=frame(name)+be(len(data))+binary_hash(entry["sha256"])
                files[name]=data
            assert sha(ads)==chapter["receiptSha256"]
            chapter_hashes.append(sha(ads))
            with wave.open(io.BytesIO(files[ORDER[0]]),"rb") as w:
                assert (w.getframerate(),w.getnchannels(),w.getsampwidth())==(24000,1,2)
                pcm=w.readframes(w.getnframes())
            assert pcm==r[0]+bytes(6240*2)
            assert files[ORDER[1]]==f"{b['block']}\t0\t{len(r[0])//2}\n".encode()
        final=sha(ascii("holos-emotion-final-receipt-v1\n")+binary_hash(sha(body))+binary_hash(ipc)+
                  binary_hash(paced)+be(len(chapter_hashes))+b"".join(map(binary_hash,chapter_hashes)))
        assert final==state["finalReceiptSha256"] and receipts==expect(202,request("PUT",aid,body))
        expect(409,request("PUT",aid,body+b"\n"))
        # Fail on chapter 2 after successfully rendering chapter 1; never expose chapter 1 partial audio.
        fail_blocks=[blocks[0],block(2,9,[segment("Not Ukrainian.",True)])]
        _,bad_body=request_plan(fail_blocks)
        failed="/v1/jobs/"+secrets.token_hex(16)
        expect(202,request("PUT",failed,bad_body))
        failure=wait_terminal(failed)
        assert failure["state"]=="failed" and "finalReceiptSha256" not in failure
        expect(409,request("GET",failed+"/chapters/0/chapter.wav"))
        canceled="/v1/jobs/"+secrets.token_hex(16)
        expect(202,request("PUT",canceled,body))
        expect(202,request("DELETE",canceled))
        assert request("GET",canceled+"/chapters/0/chapter.wav")[0] in (404,409)

        # Old routes stay available while the experiment is enabled.
        old={"text":PART2,"textMode":MODE,"speed":1.1}
        adaptive={"adaptiveVoiceVersion":1}
        flash={"audioAddonVersion":1,"audioAddons":["flashsr"]}
        old_samples=[]
        for data,rate in [
            ({"text":PART2,"speed":1.1},24000),(old,24000),
            ({**old,**adaptive,"voice":B,"recipe":RB},24000),
            ({**old,**flash,"voice":A,"recipe":FLA},48000),
            ({**old,**adaptive,**flash,"voice":B,"recipe":FLB},48000),
        ]:
            status,headers,pcm,latency=request("POST",OLD,encoded(data))
            assert status==200 and headers["x-holos-sample-rate"]==str(rate) and "x-holos-emotion-recipe" not in headers
            old_samples.append(len(pcm)//2)
        receipt={"trustedLoopbackHttps":True,"authRequired":True,"legacyModesPcmFrames":old_samples,
          "safeOverLimitAndInvalidRejections":True,"actualStreamAbortAndNextPcmMs":release_ms,
          "busyResponsesAfterAbort":busy,"noPartialFailedOfflineChapter":True,"offlineCancelledUnavailable":True,
          "exactRetry202VsChangedConflict409":True,"negotiated":scope,
          "live":[dict(d,firstPcmHttpMs=t,livePcmSha256=sha(p),liveRequestSha256=r) for p,d,t,r in live],
          "submit":{k:v for k,v in receipts.items() if k!="id"},"chapterReceipts":state["emotionChapterReceipts"],
          "pacingPlanSha256":paced,"finalReceiptSha256":final}
        (out/"wire-receipt.json").write_text(json.dumps(receipt,indent=2)+"\n")
        vectors={"syntheticLiveUtf8":encoded(blocks[0]).decode(),"syntheticSaveUtf8":body.decode(),
                 "recipe":PROFILE,"receipt":receipt}
        (out/"canonical-synthetic-test-vector.json").write_text(json.dumps(vectors,ensure_ascii=False,indent=2)+"\n")
        print(json.dumps(receipt))
    finally:
        if endpoint: endpoint.close()
        proc.terminate()
        try: proc.wait(timeout=12)
        except subprocess.TimeoutExpired: proc.kill(); proc.wait()
