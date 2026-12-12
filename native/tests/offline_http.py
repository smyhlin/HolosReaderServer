"""Run against the production binary and operator-provided pinned CPU assets."""
import hashlib
import http.client
import ipaddress
import json
import os
from pathlib import Path
import secrets
import socket
import ssl
import subprocess
import sys
import time
import wave
from inbound_only import restrict_server
from https_fixture import TrustedEndpoint

binary, assets, library, destination = sys.argv[1:]
token = secrets.token_hex(32)
env = dict(os.environ, HOLOS_OFFLINE="1", HOLOS_TOKEN=token, HOLOS_TIMING_DIAGNOSTICS="1")
private_ip = os.environ.get("HOLOS_TEST_PRIVATE_LAN_IP")
https_mode = os.environ.get("HOLOS_TEST_HTTPS")
args = [binary, "--assets", assets, "--ort-library", library, "--threads", "2"]
if private_ip:
    # Only the disposable no-uplink LAN namespace exercises interface lookup.
    # The general fixture continues to forbid all outbound connections.
    literal = ipaddress.ip_address(private_ip)
    assert not https_mode and literal.version == 6 and literal in ipaddress.ip_network("fd00::/8")
    assert {name for _, name in socket.if_nameindex()} == {"lo", "holoslan0", "holoslan1"}
    args += ["--allow-private-lan-http", "--bind", private_ip, "--port", "18788"]
else:
    args += ["--port", "0"]
process = subprocess.Popen(args, preexec_fn=None if private_ip else restrict_server,
                           env=env, stdout=subprocess.PIPE, text=True)
endpoint = None
try:
    ready = process.stdout.readline().strip()
    assert ready.startswith("Holos Reader Server "), f"Gateway not ready: {ready!r}"
    port = int(ready.rsplit(":", 1)[1])
    if private_ip:
        assert ready.endswith(f"[{private_ip}]:{port}")
    tls_identity = "127.0.0.1" if https_mode == "ip" else "localhost"
    if https_mode in ("1", "ip"):
        endpoint = TrustedEndpoint(port, identity=tls_identity)

        def reject_tls(host, tls_port, context):
            alien=http.client.HTTPSConnection(host,tls_port,context=context,timeout=5)
            try:
                alien.request("GET","/v1/capabilities")
            except ssl.SSLCertVerificationError:
                pass
            else:
                raise AssertionError("untrusted origin accepted")
            finally:
                alien.close()

        reject_tls(tls_identity, endpoint.port, ssl.create_default_context())
        if https_mode == "ip":
            # Both leaves chain to the same trusted CA; only the IP SAN differs.
            mismatched = TrustedEndpoint(port, identity="127.0.0.2", authority=endpoint.authority)
            try:
                reject_tls(tls_identity, mismatched.port, endpoint.client_context)
            finally:
                mismatched.close()
        else:
            reject_tls("127.0.0.1", endpoint.port, endpoint.client_context)

    def connection():
        if endpoint:
            return http.client.HTTPSConnection(tls_identity,endpoint.port,
                                               context=endpoint.client_context,timeout=90)
        return http.client.HTTPConnection(private_ip or "127.0.0.1",port,timeout=90)

    def request(method, route, body=None, authorized=True, verify_artifact=False):
        conn = connection()
        headers = {"Content-Type": "application/json"}
        if authorized:
            headers["Authorization"] = "Bearer " + token
        conn.request(method, route, json.dumps(body) if body else None, headers)
        res = conn.getresponse()
        data = res.read()
        if verify_artifact and res.status == 200:
            assert int(res.getheader("Content-Length")) == len(data)
            assert res.getheader("X-Holos-Content-SHA256") == hashlib.sha256(data).hexdigest()
        conn.close()
        return res.status, data

    rate = 44100 if env.get("HOLOS_MODEL") == "supertonic-3" else 24000
    pause = rate * 260 // 1000
    assert request("GET","/v1/capabilities",authorized=False)[0]==401
    status,data=request("GET","/v1/capabilities")
    capabilities=json.loads(data)
    assert status==200 and capabilities["apiVersion"]==1
    assert capabilities["live"]["sampleRate"]==rate
    assert capabilities["offline"]["cacheVersion"]==2
    recipe=capabilities["offline"]["recipe"]
    voices = json.loads(request("GET", "/v1/voices")[1])["voices"]
    assert voices[0]["sample_rate"] == rate
    chapter = {"blocks": [{"id": 2, "text": "Привіт! Це перший абзац."},
                          {"id": 7, "text": "Це другий абзац."}]}
    assert request("POST", "/v1/jobs", chapter, False)[0] == 401
    assert request("POST", "/v1/jobs", {"blocks": chapter["blocks"][::-1]})[0] == 400
    bad={"blocks":[{"id":2,"segments":["Привіт!"]*17}]}
    assert request("POST","/v1/jobs",bad)[0]==400
    def submit(body):
        status, data = request("POST", "/v1/jobs", body)
        assert status == 202
        return "/v1/jobs/" + json.loads(data)["id"]

    def live():
        start = time.monotonic()
        conn=connection()
        conn.request("POST","/v1/synthesize",json.dumps({"text":"Привіт!", "voice":capabilities["live"]["voice"]}),
                     {"Content-Type":"application/json","Authorization":"Bearer "+token})
        res=conn.getresponse()
        assert res.status==200 and res.getheader("Content-Type")=="audio/pcm"
        assert res.getheader("X-Holos-Audio-Format")=="pcm_s16le"
        assert int(res.getheader("X-Holos-Sample-Rate"))==rate
        assert res.getheader("X-Holos-Channels")=="1"
        assert res.getheader("X-Holos-Recipe")==capabilities["live"]["recipe"]
        assert (size:=len(res.read())) > 0 and size%2==0
        conn.close()
        return round((time.monotonic() - start) * 1000, 1)

    key = "/v1/jobs/" + secrets.token_hex(16)
    assert request("PUT",key,{**chapter,"config":{"recipe":"unknown","speed":1}})[0]==412
    keyed={**chapter,"config":{"recipe":recipe,"speed":1}}
    status,data=request("PUT",key,keyed)
    assert status==202 and json.loads(data)["requestSha256"]==hashlib.sha256(json.dumps(keyed).encode()).hexdigest()
    assert request("PUT", key, keyed)[0] == 202
    assert request("PUT", key, {"blocks": chapter["blocks"][:1]})[0] == 409
    assert request("DELETE", key)[0] == 202
    for _ in range(100):
        status, data = request("GET", key)
        if status == 404: break
        if json.loads(data)["state"] == "cancelled":
            assert request("DELETE", key)[0] == 202
            break
        time.sleep(.05)
    idle = live()
    job = submit(chapter)
    mixed = live()
    deadline = time.monotonic() + 90
    while time.monotonic() < deadline:
        status, data = request("GET", job)
        state = json.loads(data)
        assert status == 200 and state["state"] in ("queued", "rendering", "ready")
        if state["state"] == "ready":
            break
        time.sleep(0.05)
    assert [state[k] for k in ("state","totalBlocks","completedBlocks","recipe")] == ["ready",2,2,recipe]
    out = Path(destination)
    out.mkdir(exist_ok=True)
    def spooled_bytes():
        status, data = request("GET", "/v1/diagnostics/timings")
        assert status == 200
        return json.loads(data)["spool"]["spooledBytes"]

    retained = 0
    for name in ("chapter.wav", "chapter.wav.idx", "chapter.wav.ready", "chapter.wav.timing.v1.json"):
        assert request("GET", job + "/" + name, authorized=False)[0] == 401
        status, data = request("GET", job + "/" + name, verify_artifact=True)
        assert status == 200
        retained += len(data)
        (out / name).write_bytes(data)
    assert spooled_bytes() == retained
    rows = [list(map(int, line.split())) for line in (out / "chapter.wav.idx").read_text().splitlines()]
    with wave.open(str(out / "chapter.wav")) as w:
        assert w.getparams()[:3] == (1, 2, rate)
        assert [r[0] for r in rows] == [2, 7]
        start = 0
        for _, offset, count in rows:
            assert offset == start and count > 0
            assert any(w.readframes(count))
            assert w.readframes(pause) == bytes(2*pause)
            start += count + pause
        assert w.getnframes() == start
    assert request("DELETE", job)[0] == 202
    assert request("GET", job)[0] == 404
    assert spooled_bytes() == 0
    split_block = {"id": 72, "segments": ["Привіт!", "Другий абзац."]}
    book = submit({"chapters": [{"id": 3, **chapter},
                                {"id": 19, "blocks": [chapter["blocks"][0], split_block]}]})
    deadline = time.monotonic()+90
    while time.monotonic()<deadline:
        book_state=json.loads(request("GET",book)[1])
        if book_state["chapters"][0]["ready"]: break
        time.sleep(.025)
    assert book_state["chapters"][0] == {"id":3,"ready":True}
    assert request("GET",book+"/chapters/3/chapter.wav.ready")[0]==200
    while time.monotonic()<deadline:
        book_state=json.loads(request("GET",book)[1])
        if book_state["state"]=="ready": break
        time.sleep(.025)
    assert book_state["chapters"]==[{"id":3,"ready":True},{"id":19,"ready":True}]
    assert book_state["completedBlocks"]==book_state["totalBlocks"]==4
    status,data=request("GET",book+"/chapters/19/chapter.wav.idx",verify_artifact=True)
    assert status==200 and [int(row.split()[0]) for row in data.splitlines()]==[2,72]
    assert request("GET",book+"/chapters/7/chapter.wav")[0]==404
    assert request("DELETE",book)[0]==202
    if os.environ.get("HOLOS_BENCHMARK") == "1":
        from statistics import median
        def timing():
            conn=connection()
            begin=time.monotonic_ns()
            conn.request("POST","/v1/synthesize",json.dumps({"text":"Привіт! Це перевірка."}),
                         {"Content-Type":"application/json","Authorization":"Bearer "+token})
            response=conn.getresponse()
            assert response.status==200 and response.read(2)
            first_pcm=(time.monotonic_ns()-begin)/1e6
            assert response.read()
            complete=(time.monotonic_ns()-begin)/1e6
            conn.close()
            return [round(first_pcm,1),round(complete,1)]
        baseline=[timing() for _ in range(8)]
        heavy=submit({"blocks":[{"id":i,"text":"Привіт! Це перевірка українського озвучення."} for i in range(40)]})
        deadline=time.monotonic()+15
        while json.loads(request("GET",heavy)[1])["state"]!="rendering":
            assert time.monotonic()<deadline
        loaded=[timing() for _ in range(8)]
        assert json.loads(request("GET",heavy)[1])["state"]=="rendering"
        assert request("DELETE",heavy)[0]==202
        deadline=time.monotonic()+30
        while json.loads(request("GET",heavy)[1])["state"]!="cancelled":
            assert time.monotonic()<deadline
            time.sleep(.025)
        assert request("DELETE",heavy)[0]==202
        print(json.dumps({"unit":"ms","columns":["first_pcm","complete"],
                          "idle":baseline,"mixed":loaded,
                          "idle_medians":list(map(median,zip(*baseline))),
                          "mixed_medians":list(map(median,zip(*loaded)))}))
    mode = "reader-prepared-v1"
    prepared_live = {"text": "Дванадцять яблук?", "textMode": mode}
    if mode in capabilities["live"].get("textModes", []):
        assert mode in capabilities["offline"]["textModes"]
        assert request("POST","/v1/synthesize",{**prepared_live,"text":"12"}) == (
            422,b'{"error":"invalid_prepared_text"}')
        conn=connection()
        conn.request("POST","/v1/synthesize",json.dumps(prepared_live),
                     {"Content-Type":"application/json","Authorization":"Bearer "+token})
        response=conn.getresponse()
        assert response.status==200 and response.getheader("X-Holos-Text-Mode")==mode
        assert any(response.read())
        conn.close()
        # Use the current Reader's keyed, chapter-scoped route, not the legacy
        # unkeyed single-chapter convenience route, for the prepared retry test.
        prepared_config={"recipe":recipe,"speed":1.1,"textMode":mode}
        prepared_job={"config":prepared_config,"chapters":[{"id":3,"blocks":[
            {"id":2,"segments":["Четвертого травня.","Було дванадцять."]},
            {"id":7,"text":"Три цілі чотирнадцять сотих літра."}]}]}
        invalid={"config":prepared_config,"chapters":[{"id":3,"blocks":[
            {"id":2,"segments":["Синтетичне.","٣,١٤"]}]}]}
        prepared_path="/v1/jobs/"+secrets.token_hex(16)
        assert request("PUT",prepared_path,invalid)==(422,b'{"error":"invalid_prepared_text"}')
        assert request("GET",prepared_path)[0]==404  # Validation must not reserve the key.
        expected_digest=hashlib.sha256(json.dumps(prepared_job).encode()).hexdigest()
        status,body=request("PUT",prepared_path,prepared_job)
        assert status==202
        expected_receipt={"id":prepared_path.rsplit("/",1)[1],"recipe":recipe,
                          "requestSha256":expected_digest,"textMode":mode}
        assert json.loads(body)==expected_receipt
        status,body=request("PUT",prepared_path,prepared_job)
        assert status==202 and json.loads(body)==expected_receipt
        changed={**prepared_job,"config":{**prepared_config,"speed":1.25}}
        assert request("PUT",prepared_path,changed)==(409,b'{"error":"job_id_conflict"}')
        # A retry without the text mode is also different and cannot silently
        # convert this admitted prepared job into a legacy raw-text job.
        legacy={**prepared_job,"config":{"recipe":recipe,"speed":1.1}}
        assert request("PUT",prepared_path,legacy)==(409,b'{"error":"job_id_conflict"}')
        deadline=time.monotonic()+60
        while True:
            status,body=request("GET",prepared_path)
            assert status==200
            receipt=json.loads(body)
            assert receipt["textMode"]==mode and receipt["requestSha256"]==expected_digest
            assert receipt["speed"]==prepared_config["speed"], "poll widened inference float"
            if receipt["state"]=="ready": break
            assert receipt["state"] in ("queued","rendering") and time.monotonic()<deadline
            time.sleep(.05)
        assert receipt["chapters"]==[{"id":3,"ready":True}]
        artifact_path=prepared_path+"/chapters/3"
        status, data=request("GET",artifact_path+"/chapter.wav",verify_artifact=True)
        assert status==200
        prepared_dir=out / "prepared"
        prepared_dir.mkdir(exist_ok=True)
        (prepared_dir / "chapter.wav").write_bytes(data)
        status,index=request("GET",artifact_path+"/chapter.wav.idx",verify_artifact=True)
        prepared_rows=[list(map(int,line.split())) for line in index.splitlines()]
        assert status==200 and [row[0] for row in prepared_rows]==[2,7]
        with wave.open(str(prepared_dir / "chapter.wav")) as wav:
            assert wav.getparams()[:3] == (1, 2, rate)
            offset=0
            for _, start_frame, speech_frames in prepared_rows:
                assert start_frame==offset and speech_frames>0 and any(wav.readframes(speech_frames))
                assert wav.readframes(pause)==bytes(2*pause)
                offset+=speech_frames+pause
            assert wav.getnframes()==offset
        (prepared_dir / "chapter.wav.idx").write_bytes(index)
        status,ready=request("GET",artifact_path+"/chapter.wav.ready",verify_artifact=True)
        assert status==200
        (prepared_dir / "chapter.wav.ready").write_bytes(ready)
        assert request("DELETE",prepared_path)[0]==202

        # One rounding direction, its opposite, and an exact binary control:
        # the main artifact job uses 1.10, the small controls use 1.15/1.25.
        for control_speed in (1.15, 1.25):
            path="/v1/jobs/"+secrets.token_hex(16)
            control={"config":{**prepared_config,"speed":control_speed},
                     "chapters":[{"id":3,"blocks":[{"id":2,"text":"Тест."}]}]}
            checksum=hashlib.sha256(json.dumps(control).encode()).hexdigest()
            status,first=request("PUT",path,control)
            assert status==202 and json.loads(first)["requestSha256"]==checksum
            assert request("PUT",path,control)==(202,first)
            different={**control,"config":{**control["config"],"speed":1.35}}
            assert request("PUT",path,different)==(409,b'{"error":"job_id_conflict"}')
            deadline=time.monotonic()+30
            while True:
                status,poll=request("GET",path)
                assert status==200
                poll=json.loads(poll)
                assert poll["speed"]==control_speed and poll["requestSha256"]==checksum
                if poll["state"]=="ready": break
                assert poll["state"] in ("queued","rendering") and time.monotonic()<deadline
                time.sleep(.05)
            assert request("DELETE",path)[0]==202
    else:
        assert request("POST","/v1/synthesize",prepared_live)==(422,b'{"error":"unsupported_text_mode"}')
    assert request("POST","/v1/synthesize",{**prepared_live,"textMode":"unknown"})==(
        422,b'{"error":"unsupported_text_mode"}')

    if rate == 24000:
        for source in ("12", "Код 012. Дата — 04.05.2024.", "Четвертого травня. Було дванадцять!"):
            status, pcm = request("POST", "/v1/synthesize", {"text": source})
            assert status == 200 and len(pcm) >= rate//2 and len(pcm)%2 == 0 and any(pcm)
        empty_job = submit({"blocks": [{"id": 2, "text": "ASCII only."}]})
        deadline = time.monotonic()+30
        while True:
            failed = json.loads(request("GET",empty_job)[1])
            if failed["state"] == "failed": break
            assert failed["state"] in ("queued","rendering") and time.monotonic()<deadline
            time.sleep(.05)
        assert failed["failureCode"] == "no_speech" and failed["completedBlocks"] == 0
        assert request("GET",empty_job+"/chapter.wav")[0] == 409
        assert request("DELETE",empty_job)[0] == 202

        # A prepared Holos passage unsupported on its own must not disappear
        # after an earlier segment emitted PCM, in either negotiated format.
        assert mode in capabilities["offline"]["textModes"]
        for fmt in capabilities["offline"].get("audioFormats", ["pcm_s16le"]):
            path = "/v1/jobs/" + secrets.token_hex(16)
            payload = {
                "config": {"recipe": recipe, "speed": 1, "textMode": mode, "audioFormat": fmt},
                "chapters": [{"id": 3, "blocks": [{"id": 2, "segments": ["Привіт!", "English"]}]}],
            }
            assert request("PUT", path, payload)[0] == 202
            deadline = time.monotonic() + 30
            while True:
                status, body = request("GET", path)
                assert status == 200
                failed = json.loads(body)
                if failed["state"] == "failed":
                    break
                assert failed["state"] in ("queued", "rendering") and time.monotonic() < deadline
                time.sleep(.05)
            assert failed["failureCode"] == "no_speech" and failed["completedBlocks"] == 0
            assert failed["chapters"] == [{"id": 3, "ready": False}]
            audio = "chapter.ogg" if fmt == "ogg_opus" else "chapter.wav"
            for name in (audio, "chapter.wav.idx", "chapter.wav.ready", "chapter.wav.timing.v1.json"):
                assert request("GET", path + "/chapters/3/" + name) == (409, b'{"error":"chapter_unavailable"}')
            assert spooled_bytes() == 0
            assert request("DELETE", path)[0] == 202

        numeric_job = submit({"blocks": [{"id": 2, "text": "12"}, {"id": 7, "text": "Розділ 2024."}]})
        deadline = time.monotonic()+30
        while True:
            state=json.loads(request("GET",numeric_job)[1])
            if state["state"]=="ready": break
            assert state["state"] in ("queued","rendering") and time.monotonic()<deadline
            time.sleep(.05)
        status, index = request("GET",numeric_job+"/chapter.wav.idx",verify_artifact=True)
        assert status==200 and [int(line.split()[0]) for line in index.splitlines()]==[2,7]
        assert request("DELETE",numeric_job)[0]==202
    first = submit({"blocks": [{"id": i, "text": "Привіт!"} for i in range(16)]})
    queued = [submit(chapter) for _ in range(3)]
    assert request("POST", "/v1/jobs", chapter)[0] == 503
    assert request("DELETE", queued[0])[0] == 202
    assert request("GET", queued[0])[0] == 404
    assert request("DELETE", first)[0] == 202
    print(json.dumps(dict(index=rows, frames=start, idle_live_ms=idle, mixed_live_ms=mixed)))
finally:
    if endpoint:
        endpoint.close()
    process.terminate()
    process.wait(timeout=90)
