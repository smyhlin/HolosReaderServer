"""Test default-off wire and negative production-shaped opt-in over isolated trusted HTTPS.
No Emotion weights or unverified terms are passed to a normal runtime.
"""
import hashlib
import http.client
import json
import os
from pathlib import Path
import secrets
import select
import subprocess
import sys
import tempfile

from https_fixture import TrustedEndpoint
from inbound_only import restrict_server

ordinary, local, assets, ort, output=sys.argv[1:]
out=Path(output)
out.mkdir(mode=0o700)
text="Це звича́йна переві́рка на сухо́му голосі."
env={k:v for k,v in os.environ.items() if not k.startswith("HOLOS_")}
env["HOLOS_OFFLINE"]="1"
with tempfile.TemporaryDirectory(prefix="holos-local-policy-") as tmp:
    base=Path(tmp)
    env["TMPDIR"]=tmp
    token=secrets.token_hex(32)
    auth=base/"token"
    auth.write_text(token)
    auth.chmod(0o600)
    flags=["--port","0","--assets",assets,"--ort-library",ort,"--threads","1","--adaptive-voices","--token-file",str(auth)]
    invalid=base/"invalid.json"
    invalid.write_text('{"schemaVersion":1,"terms":{"operatorReviewedExactTermsForLocalUse":false}}')
    invalid.chmod(0o600)
    trials=[
        (ordinary,flags+["--local-emotion-manifest",str(invalid)]),
        (local,flags+["--local-emotion-manifest",str(invalid)]),
        (local,flags+["--bind","0.0.0.0","--local-emotion-manifest",str(invalid)]),
        (local,flags+["--flashsr","--local-emotion-manifest",str(invalid)]),
        (local,flags+["--local-emotion-manifest","http://127.0.0.1:9999/local.json"]),
        (local,flags+["--emotion-f16-graph",str(invalid)]),
        (local,flags+["--local-emotion-manifest",str(invalid),"--local-emotion-manifest",str(invalid)]),
    ]
    for binary,arguments in trials:
        proc=subprocess.run([binary,*arguments],env=env,preexec_fn=restrict_server,timeout=6,capture_output=True)
        assert proc.returncode!=0 and b"listening on" not in proc.stdout
        assert str(invalid).encode() not in proc.stderr,"manifest path leaked"
    def test_disabled(binary):
        proxy=None
        child=subprocess.Popen([binary,*flags],env=env,preexec_fn=restrict_server,stdout=subprocess.PIPE,text=True)
        try:
            assert select.select([child.stdout],[],[],30)[0]
            s=child.stdout.readline()
            assert s.startswith("Holos Reader Server ort-cpu listening on 127.0.0.1:"),s[:120]
            proxy=TrustedEndpoint(int(s.rsplit(":",1)[1]),identity="127.0.0.1")
            def get(method,path,body=None,with_token=True):
                c=http.client.HTTPSConnection("127.0.0.1",proxy.port,context=proxy.client_context,timeout=12)
                h={"Content-Type":"application/json"} if body else {}
                if with_token: h["Authorization"]="Bearer "+token
                try:
                    c.request(method,path,body,headers=h)
                    r=c.getresponse()
                    return r.status,r.read()
                finally:c.close()
            assert get("GET","/v1/capabilities",with_token=False)[0]==401
            st,metadata=get("GET","/v1/capabilities")
            assert st==200 and "emotionPreparedBlock" not in json.loads(metadata)
            assert get("GET","/v1/experiments/emotion")[0]==404
            assert get("POST","/v1/synthesize-prepared-block",b"{}")[0]==404
            b=json.dumps({"config":{"emotionPreparedBlockVersion":1},"chapters":[]}).encode()
            assert get("PUT","/v1/jobs/"+secrets.token_hex(16),b)[0]!=202
            req=json.dumps({"textMode":"reader-prepared-v1","text":text,"speed":1.15},ensure_ascii=False).encode()
            s,pcm=get("POST","/v1/synthesize",req)
            assert s==200 and len(pcm)>1000
            return metadata,pcm
        finally:
            if proxy: proxy.close()
            child.terminate()
            try:child.wait(timeout=8)
            except subprocess.TimeoutExpired:child.kill();child.wait()
    default,normal_pcm=test_disabled(ordinary)
    opt_off,local_pcm=test_disabled(local)
    assert default==opt_off and normal_pcm==local_pcm
    data={"trustedLocalHttps":True,"defaultOffCapabilitiesExactlyEqual":True,"ordinaryPreparedPcmIdentical":True,
          "operatorLocalRouteUnavailableWithoutManifest":True,"labRouteAbsent":True,"unauthorized401":True,
          "negativeStartupOptions":len(trials),
          "capabilitiesSha256":hashlib.sha256(default).hexdigest(),"pcmSha256":hashlib.sha256(normal_pcm).hexdigest(),
          "checkpointClassifierUsed":False}
    (out/"default-off-receipt.json").write_text(json.dumps(data,indent=2)+"\n")
    print(json.dumps(data))
