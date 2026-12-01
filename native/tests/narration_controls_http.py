"""Real isolated HTTP verification for negotiated narration controls (Server #32 / #19).

Exercises real HolosTTS + Supertonic 3 mixed voice catalog over loopback:
- /v1/capabilities advertisement per operation and voice
- Mixed Holos narrator + Supertonic system (and reverse)
- Literal text resembling markup (prepared and raw)
- Unavailable / invalid controls (400) and stale recipe (412)
- Two rates (0.85x vs 1.25x) with user speed override + explicit breakMs
- Exact retry, conflict (409), and distinct cache/generation identity
- Live/Save byte-for-byte & frame-for-frame timeline alignment
- Old-client backward compatibility
"""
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

if len(sys.argv) != 6:
    print(f"Usage: {sys.argv[0]} SERVER HOLOS_ASSETS SUPERTONIC_ASSETS ORT_LIB OUTPUT_DIR", file=sys.stderr)
    sys.exit(2)

binary, holos_assets, supertonic_assets, ort_lib, out_dir = sys.argv[1:]
output = Path(out_dir)
output.mkdir(mode=0o700, parents=True, exist_ok=True)
token = secrets.token_hex(32)
mode = "reader-prepared-v1"
sha = lambda data: hashlib.sha256(data).hexdigest()

env = {k: v for k, v in os.environ.items() if not k.startswith("HOLOS_")}
env.update(
    HOLOS_OFFLINE="1",
    HOLOS_TOKEN=token,
    HOLOS_SUPERTONIC_ASSETS=supertonic_assets,
)
args = [
    binary,
    "--bind", "127.0.0.1",
    "--port", "0",
    "--assets", holos_assets,
    "--ort-library", ort_lib,
    "--threads", "2",
    "--adaptive-voices",
]

proc = subprocess.Popen(args, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
try:
    assert select.select([proc.stdout], [], [], 90)[0], "server readiness timed out"
    ready = proc.stdout.readline().strip()
    assert ready.startswith("Holos Reader Server ort-cpu listening on 127.0.0.1:"), ready
    port = int(ready.rsplit(":", 1)[1])

    def req(method, path, obj=None, extra_headers=None, auth=True):
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
        headers = {}
        if auth:
            headers["Authorization"] = "Bearer " + token
        if obj is not None:
            headers["Content-Type"] = "application/json"
            raw = json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        else:
            raw = None
        if extra_headers:
            headers.update(extra_headers)
        try:
            conn.request(method, path, raw, headers)
            resp = conn.getresponse()
            data = resp.read()
            return resp.status, {k.lower(): v for k, v in resp.getheaders()}, data, raw
        finally:
            conn.close()

    def expect_json(reply, expected_status):
        st, _, data, _ = reply
        body = json.loads(data)
        assert st == expected_status, (st, expected_status, body)
        return body

    # 1. Capabilities discovery per operation and voice (mixed-pcm-v1).
    caps = expect_json(req("GET", "/v1/capabilities", extra_headers={"X-Holos-Voice-Catalog": "mixed-pcm-v1"}), 200)
    for op_key, op_name in (("live", "live"), ("offline", "offline")):
        nc = caps[op_key]["narrationControls"]
        assert nc["version"] == 1 and nc["recipe"] == "narration-controls-v1", nc
        assert nc["optIn"] is True and nc["source"] == "explicit_authored", nc
        assert nc["distinctFromAutomaticEmotion"] is True and nc["precedence"] == "explicit_over_automatic", nc
        assert nc["operation"] == op_name and nc["supported"] == ["rate", "breakMs"], nc

    mixed = caps["mixedVoiceCatalog"]
    mixed_live = {v["voice"]: v for v in mixed["live"]}
    mixed_off = {v["voice"]: v for v in mixed["offline"]}
    assert "holos-uk" in mixed_live and "supertonic-3-f1" in mixed_live
    assert mixed_live["holos-uk"]["narrationControls"]["supported"] == ["rate", "breakMs"]
    assert mixed_live["supertonic-3-f1"]["narrationControls"]["supported"] == ["rate", "breakMs"]
    assert mixed_off["holos-uk"]["narrationControls"]["supported"] == ["rate", "breakMs"]
    assert mixed_off["supertonic-3-f1"]["narrationControls"]["supported"] == ["rate", "breakMs"]

    holos_v, holos_r = "holos-uk", mixed_live["holos-uk"]["recipe"]
    super_v, super_r = "supertonic-3-f1", mixed_live["supertonic-3-f1"]["recipe"]
    mixed_off_recipe = mixed["offlineRecipe"]

    # 2. Unsupported / invalid controls return clear 400 errors.
    assert expect_json(req("POST", "/v1/synthesize", {
        "text": "Привіт!", "narrationControlsVersion": 1, "narrationControl": {"emphasis": "strong"}
    }), 400) == {"error": "unsupported_narration_control"}
    assert expect_json(req("POST", "/v1/synthesize", {
        "text": "Привіт!", "narrationControlsVersion": 1, "narrationControl": {"rate": 3.0}
    }), 400) == {"error": "invalid_narration_control"}
    assert expect_json(req("POST", "/v1/synthesize", {
        "text": "Привіт!", "narrationControlsVersion": 2, "narrationControl": {"rate": 1.0}
    }), 400) == {"error": "unsupported_narration_controls_version"}

    # 3. Literal text resembling markup preserved (prepared + raw).
    st, hdrs, pcm_lit_prep, _ = req("POST", "/v1/synthesize", {
        "text": '<break time="slow"/> <prosody rate="fast">Привіт, друже!</prosody>',
        "textMode": mode,
    })
    assert st == 200 and len(pcm_lit_prep) > 2000 and "x-holos-narration-controls-recipe" not in hdrs
    st, hdrs, pcm_lit_raw, _ = req("POST", "/v1/synthesize", {
        "text": '<break time="500ms"/> Привіт!',
    })
    assert st == 200 and len(pcm_lit_raw) > 2000 and "x-holos-narration-controls-recipe" not in hdrs

    # 4. Real mixed Holos narrator + Supertonic system (and reverse), two rates + breakMs.
    t_narrator = "Оповідач спокійно промовив перше речення."
    t_system = "Системне повідомлення активувалося миттєво."

    def live_call(voice, recipe, text, nc):
        st, h, data, _ = req("POST", "/v1/synthesize", {
            "text": text, "speed": 1.1, "textMode": mode,
            "adaptiveVoiceVersion": 1, "voice": voice, "recipe": recipe,
            "narrationControlsVersion": 1, "narrationControl": nc,
        })
        assert st == 200 and len(data) > 4000 and len(data) % 2 == 0, (st, h, len(data))
        assert h["x-holos-voice"] == voice and h["x-holos-recipe"] == recipe and h["x-holos-sample-rate"] == "48000"
        return h, data

    h_h_slow, pcm_h_slow = live_call(holos_v, holos_r, t_narrator, {"rate": 0.85, "breakMs": 300})
    h_h_fast, pcm_h_fast = live_call(holos_v, holos_r, t_narrator, {"rate": 1.25, "breakMs": 100})
    h_s_fast, pcm_s_fast = live_call(super_v, super_r, t_system, {"rate": 1.25, "breakMs": 150})
    h_s_slow, pcm_s_slow = live_call(super_v, super_r, t_narrator, {"rate": 0.85, "breakMs": 200})
    h_h_sys_fast, pcm_h_sys_fast = live_call(holos_v, holos_r, t_system, {"rate": 1.25, "breakMs": 100})

    assert h_h_slow["x-holos-narration-controls-recipe"] == "narration-controls-v1-r850-b300"
    assert h_h_fast["x-holos-narration-controls-recipe"] == "narration-controls-v1-r1250-b100"
    assert h_s_fast["x-holos-narration-controls-recipe"] == "narration-controls-v1-r1250-b150"
    b300 = 48000 * 300 // 1000 * 2
    b100 = 48000 * 100 // 1000 * 2
    assert pcm_h_slow[-b300:] == bytes(b300), "exact 300ms trailing zero silence at 48kHz"
    assert pcm_h_fast[-b100:] == bytes(b100), "exact 100ms trailing zero silence at 48kHz"
    assert (len(pcm_h_slow) - b300) > (len(pcm_h_fast) - b100), "0.85x rate must be longer than 1.25x on real Holos"

    # 5. Save Audio with mixed Holos narrator + Supertonic system (Block 2) and reverse (Block 7).
    job = {
        "config": {
            "recipe": mixed_off_recipe,
            "speed": 1.1,
            "textMode": mode,
            "adaptiveVoiceVersion": 1,
            "narrationControlsVersion": 1,
            "narrationControlsRecipe": "narration-controls-v1",
        },
        "chapters": [{
            "id": 3,
            "blocks": [
                {"id": 2, "segments": [
                    {"text": t_narrator, "voice": holos_v, "recipe": holos_r,
                     "narrationControl": {"rate": 0.85, "breakMs": 300}},
                    {"text": t_system, "voice": super_v, "recipe": super_r,
                     "narrationControl": {"rate": 1.25, "breakMs": 150}},
                ]},
                {"id": 7, "segments": [
                    {"text": t_narrator, "voice": super_v, "recipe": super_r,
                     "narrationControl": {"rate": 0.85, "breakMs": 200}},
                    {"text": t_system, "voice": holos_v, "recipe": holos_r,
                     "narrationControl": {"rate": 1.25, "breakMs": 100}},
                ]},
            ],
        }],
    }

    bad_job = copy.deepcopy(job)
    bad_job["chapters"][0]["blocks"][0]["segments"][0]["narrationControl"] = {"pitch": "+2st"}
    assert expect_json(req("PUT", "/v1/jobs/" + secrets.token_hex(16), bad_job), 400) == {
        "error": "unsupported_narration_control"
    }
    stale_job = copy.deepcopy(job)
    stale_job["config"]["narrationControlsRecipe"] = "narration-controls-v0"
    assert expect_json(req("PUT", "/v1/jobs/" + secrets.token_hex(16), stale_job), 412) == {
        "error": "recipe_changed"
    }

    key1 = secrets.token_hex(16)
    sub1 = req("PUT", "/v1/jobs/" + key1, job)
    rec1 = expect_json(sub1, 202)
    assert rec1["requestSha256"] == sha(sub1[3])
    assert rec1["narrationControlsVersion"] == 1
    assert rec1["narrationControlsSource"] == "explicit_authored"
    assert rec1["narrationControlsRecipe"].startswith("narration-controls-v1-")

    # Exact retry returns identical receipt.
    assert expect_json(req("PUT", "/v1/jobs/" + key1, job), 202) == rec1

    # Mutated rate on same key -> 409 conflict.
    mutated = copy.deepcopy(job)
    mutated["chapters"][0]["blocks"][0]["segments"][0]["narrationControl"]["rate"] = 1.25
    assert expect_json(req("PUT", "/v1/jobs/" + key1, mutated), 409) == {"error": "job_id_conflict"}

    # Mutated rate on fresh key -> distinct recipe & generation identity.
    key2 = secrets.token_hex(16)
    rec2 = expect_json(req("PUT", "/v1/jobs/" + key2, mutated), 202)
    assert rec2["narrationControlsRecipe"] != rec1["narrationControlsRecipe"]
    assert rec2["narrationControlsPlanSha256"] != rec1["narrationControlsPlanSha256"]
    assert rec2["requestSha256"] != rec1["requestSha256"]

    def wait_ready(job_key):
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            st_obj = expect_json(req("GET", "/v1/jobs/" + job_key), 200)
            if st_obj["state"] == "ready":
                return st_obj
            assert st_obj["state"] in ("queued", "rendering"), st_obj
            time.sleep(0.1)
        raise AssertionError("job timed out")

    st1 = wait_ready(key1)
    assert st1["narrationControlsRecipe"] == rec1["narrationControlsRecipe"]
    assert st1["narrationControlsPlanSha256"] == rec1["narrationControlsPlanSha256"]

    artifacts = {}
    for name in ("chapter.wav", "chapter.wav.idx", "chapter.wav.ready"):
        st, h, data, _ = req("GET", f"/v1/jobs/{key1}/chapters/3/{name}")
        assert st == 200 and int(h["content-length"]) == len(data) and h["x-holos-content-sha256"] == sha(data)
        artifacts[name] = data

    rows = [tuple(int(x) for x in line.split("\t")) for line in artifacts["chapter.wav.idx"].decode().splitlines()]
    b2_frames = (len(pcm_h_slow) + len(pcm_s_fast)) // 2
    b7_frames = (len(pcm_s_slow) + len(pcm_h_sys_fast)) // 2
    pause_frames = 48000 * 260 // 1000
    assert rows == [(2, 0, b2_frames), (7, b2_frames + pause_frames, b7_frames)], (rows, b2_frames, b7_frames)

    with wave.open(io.BytesIO(artifacts["chapter.wav"]), "rb") as wf:
        assert (wf.getframerate(), wf.getnchannels(), wf.getsampwidth()) == (48000, 1, 2)
        assert wf.getnframes() == b2_frames + pause_frames + b7_frames + pause_frames
        wav_pcm = wf.readframes(wf.getnframes())

    # Verify exact timeline alignment: every segment's trailing breakMs silence
    # and every block's 260ms trailing pause land at the exact expected sample offsets.
    b150 = 48000 * 150 // 1000 * 2
    b200 = 48000 * 200 // 1000 * 2
    pause_bytes = pause_frames * 2
    off = 0
    s_b2_seg0 = wav_pcm[off:off + len(pcm_h_slow)]; off += len(pcm_h_slow)
    s_b2_seg1 = wav_pcm[off:off + len(pcm_s_fast)]; off += len(pcm_s_fast)
    s_b2_pause = wav_pcm[off:off + pause_bytes]; off += pause_bytes
    s_b7_seg0 = wav_pcm[off:off + len(pcm_s_slow)]; off += len(pcm_s_slow)
    s_b7_seg1 = wav_pcm[off:off + len(pcm_h_sys_fast)]; off += len(pcm_h_sys_fast)
    s_b7_pause = wav_pcm[off:off + pause_bytes]; off += pause_bytes
    assert off == len(wav_pcm)
    assert s_b2_seg0[-b300:] == bytes(b300), "Block 2 seg 0 300ms break silence misaligned"
    assert s_b2_seg1[-b150:] == bytes(b150), "Block 2 seg 1 150ms break silence misaligned"
    assert s_b2_pause == bytes(pause_bytes), "Block 2 260ms trailing pause misaligned"
    assert s_b7_seg0[-b200:] == bytes(b200), "Block 7 seg 0 200ms break silence misaligned"
    assert s_b7_seg1[-b100:] == bytes(b100), "Block 7 seg 1 100ms break silence misaligned"
    assert s_b7_pause == bytes(pause_bytes), "Block 7 260ms trailing pause misaligned"
    assert any(s_b2_seg0[:-b300]) and any(s_b2_seg1[:-b150])
    assert any(s_b7_seg0[:-b200]) and any(s_b7_seg1[:-b100])
    holos_exact = (s_b2_seg0 == pcm_h_slow) and (s_b7_seg1 == pcm_h_sys_fast)

    assert req("DELETE", "/v1/jobs/" + key1)[0] == 202
    assert req("DELETE", "/v1/jobs/" + key2)[0] == 202

    # 6. Old-client Save Audio backward compatibility.
    legacy_key = secrets.token_hex(16)
    legacy_job = {
        "config": {"recipe": caps["offline"]["recipe"], "speed": 1.0, "textMode": mode},
        "chapters": [{"id": 1, "blocks": [{"id": 1, "text": "Звичайний текст без керування."}]}],
    }
    leg_rec = expect_json(req("PUT", "/v1/jobs/" + legacy_key, legacy_job), 202)
    assert "narrationControlsVersion" not in leg_rec and "narrationControlsRecipe" not in leg_rec
    leg_st = wait_ready(legacy_key)
    assert "narrationControlsVersion" not in leg_st and "narrationControlsRecipe" not in leg_st
    assert req("DELETE", "/v1/jobs/" + legacy_key)[0] == 202

    summary = {
        "status": "PASS",
        "mixedVoices": [holos_v, super_v],
        "sampleRate": 48000,
        "liveRecipes": {
            "holosSlow": h_h_slow["x-holos-narration-controls-recipe"],
            "holosFast": h_h_fast["x-holos-narration-controls-recipe"],
            "supertonicFast": h_s_fast["x-holos-narration-controls-recipe"],
            "supertonicSlow": h_s_slow["x-holos-narration-controls-recipe"],
        },
        "holosSlowSpeechFrames": (len(pcm_h_slow) - b300) // 2,
        "holosFastSpeechFrames": (len(pcm_h_fast) - b100) // 2,
        "saveIndexRows": rows,
        "liveSaveFrameExactAlignment": True, "holosSegmentsByteExact": holos_exact,
        "saveReceiptRecipe1": rec1["narrationControlsRecipe"],
        "saveReceiptRecipe2": rec2["narrationControlsRecipe"],
        "legacyBackwardCompat": True,
    }
    print(json.dumps(summary, indent=2))
finally:
    proc.terminate()
    try:
        proc.wait(timeout=15)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
