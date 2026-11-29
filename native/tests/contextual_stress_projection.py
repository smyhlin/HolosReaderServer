"""Cross-check exact Reader golden bytes against the no-network C++ stress probe.
Fixtures are synthetics only. Protected info is never passed to the probe.
"""
import copy
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

PATH=Path(__file__).resolve().parent/"fixtures"/"contextual-stress"
bin=sys.argv[1]
exact=(PATH/"request.json").read_bytes()
original=json.loads(exact)
oracle=json.loads((PATH/"expected-response.json").read_bytes())
def data(j):
    return json.dumps(j,ensure_ascii=False,separators=(",",":")).encode("utf-8")
def number(x): return struct.pack(">I",x)
def field(x):
    b=x.encode("utf-8")
    return number(len(b))+b
def common(domain,j):
    return field(domain)+number(j["version"])+field(j["profile"])+field(j["textMode"])+bytes.fromhex(j["snapshotSha256"])
def addr(s):
    return number(s["segmentIndex"])+number(s["byteStart"])+number(s["byteEnd"])
def sha(s): return hashlib.sha256(s).hexdigest()
def projection(j):
    body=common("holos-reader-prepared-stress-projection-v1",j)
    body+=number(len(j["segments"]))+b"".join(number(s["segmentIndex"])+field(s["text"]) for s in j["segments"])
    body+=number(len(j["slots"]))+b"".join(addr(s)+number(len(s["allowed"]))+b"".join(map(field,s["allowed"])) for s in j["slots"])
    return sha(body)
def decisions(j):
    b=common("holos-reader-prepared-stress-decisions-v1",j)+bytes.fromhex(j["projectionSha256"])+bytes.fromhex(j["requestSha256"])
    b+=number(len(j["decisions"]))
    for s in j["decisions"]:
        b+=addr(s)+(b"\x00" if s["replacement"] is None else b"\x01"+field(s["replacement"]))
    return sha(b)
assert sha(exact)=="7b3406287501f23e9e75d2ee815d35bfbd10f3e945ef473237c9e876f496c422"
assert projection(original)==original["projectionSha256"]
assert decisions(oracle)==oracle["decisionsSha256"]
def fixture(j=original,d=None):
    if d is None: d=oracle["decisions"]
    return {"profile":j["profile"],"projectionSha256":j["projectionSha256"],"decisions":copy.deepcopy(d)}
def synthetic(j,ds):
    j["projectionSha256"]=projection(j)
    return data(j),fixture(j,ds)
def run(body,conf):
    with tempfile.TemporaryDirectory(prefix="holos-stress-probe-") as temp:
        f=Path(temp)/"synthetic-only.json"
        f.write_bytes(data(conf))
        return subprocess.run([bin,"--synthetic-decisions",str(f)],input=body,capture_output=True,timeout=4)
def yes(body,conf):
    p=run(body,conf)
    assert p.returncode==0,(p.returncode,p.stderr)
    assert len(p.stdout)<=32768
    out=json.loads(p.stdout)
    assert out["requestSha256"]==sha(body) and out["decisionsSha256"]==decisions(out)
    return out
negative=0
def no(body,conf=None,reason=None):
    global negative
    p=run(body,fixture() if conf is None else conf)
    assert p.returncode!=0 and p.stdout==b"", (p.returncode,p.stdout)
    if reason is not None: assert p.stderr.strip()==reason.encode(), (reason,p.stderr)
    negative+=1
def alter(fn,rehash=True):
    c=copy.deepcopy(original);fn(c)
    if rehash:c["projectionSha256"]=projection(c)
    return data(c),fixture(c)
def edit_location(lst,i,where,replacement):
    return {"segmentIndex":i,"byteStart":where[0],"byteEnd":where[1],"replacement":replacement}
native=yes(exact,fixture())
assert native==oracle
assert yes(exact,fixture())==native
wrapped=exact+b"\r\n"
sep=yes(wrapped,fixture())
assert sep["requestSha256"]!=native["requestSha256"] and sep["decisionsSha256"]!=native["decisionsSha256"]
assert sep["projectionSha256"]==native["projectionSha256"] and sep["decisions"]==native["decisions"]

# Verify only detached expected output: protected occurrence (segment 0) never submitted.
before=["За́мок.","За́мок.","Му́ка.","За́мок."]
out=[s.encode() for s in before]
for d in native["decisions"]:
    i,a,b,c=d["segmentIndex"],d["byteStart"],d["byteEnd"],d["replacement"]
    if c is not None: out[i]=out[i][:a]+c.encode()+out[i][b:]
assert [x.decode() for x in out]==["За́мок.","Замо́к.","Му́ка.","Замо́к."] and before[1]=="За́мок."

# Mutations recompute projection when applicable so invalid geometry is independently rejected.
no(*alter(lambda j:j["slots"][0].__setitem__("byteStart",1)),reason="non_utf8_boundary")  # continuation byte
no(*alter(lambda j:j["slots"][0].__setitem__("byteEnd",13)),reason="variant_lexical_shape")   # period is not part of lexical span
no(*alter(lambda j:j["slots"][0].__setitem__("byteEnd",10)),reason="slot_not_whole_word")   # partial word
no(*alter(lambda j:j["slots"][0].__setitem__("byteStart",2)),reason="slot_not_whole_word")  # suffix only
no(*alter(lambda j:j["slots"].insert(1,copy.deepcopy(j["slots"][0]))))
no(*alter(lambda j:j["slots"].insert(1,dict(j["slots"][0],byteStart=2))),reason="slot_overlap")
no(*alter(lambda j:j["slots"].reverse()))
no(*alter(lambda j:j["segments"].reverse()))
no(*alter(lambda j:j["segments"].append({"segmentIndex":4,"text":"За́мок."})))
no(*alter(lambda j:j["slots"].pop()))
no(*alter(lambda j:j["slots"][1].__setitem__("segmentIndex",0)))
no(*alter(lambda j:j["slots"][0].__setitem__("allowed",["За́мок","За́мок"])))
no(*alter(lambda j:j["slots"][0].__setitem__("allowed",["За́мок","Замо̀к"])))
no(*alter(lambda j:j["slots"][0].__setitem__("allowed",["За́мок","Замо́ч"])))
no(*alter(lambda j:j["slots"][0].__setitem__("allowed",["За́мок","З́амок"])))
no(*alter(lambda j:j["slots"][0].__setitem__("allowed",["За́мок","За́мо́к"])))
no(*alter(lambda j:j["slots"][0].__setitem__("allowed",["Замо́к","Замок"])))
no(*alter(lambda j:j["slots"][0].__setitem__("allowed",["За́мок","замо́к"])))
no(*alter(lambda j:j["segments"][0].__setitem__("text","За́мок. У 2026.")))
no(*alter(lambda j:j["segments"][0].__setitem__("text","За́мок. ٣")),reason="not_prepared_literal_digit")
no(*alter(lambda j:j["segments"][0].__setitem__("text","За́мок. "+'⑀'*1400)))
no(*alter(lambda j:j["segments"][0].__setitem__("text","За́мок. "+'ж'*1996)))
no(*alter(lambda j:j["segments"][0].__setitem__("raw","unprepared must never be accepted")))
no(*alter(lambda j:j.__setitem__("version",2)))
no(*alter(lambda j:j.__setitem__("profile","use-real-contextual-model")))
no(*alter(lambda j:j.__setitem__("textMode","raw-epub-v1")))
no(*alter(lambda j:j["slots"][0]["allowed"].reverse(),rehash=False),reason="projection_sha_mismatch")
no(*alter(lambda j:j.__setitem__("snapshotSha256","a"*64),rehash=False))
no(*alter(lambda j:j.__setitem__("projectionSha256","A"*64),rehash=False))
no(exact.replace(b'"version":1',b'"version":1.0'))
no(exact.replace(b'"version":1',b'"version":true'))
no(exact[:-1]+b',"version":1}')
no(b"\xef\xbb\xbf"+exact)
no(exact.replace("За́мок".encode(),b"\xff",1))
no(exact+b" "*65536)
n=fixture();n["decisions"]=n["decisions"][:-1];no(exact,n)
n=fixture();n["decisions"].reverse();no(exact,n)
n=fixture();n["decisions"][1]=copy.deepcopy(n["decisions"][0]);no(exact,n)
n=fixture();n["decisions"][2]["replacement"]="Замок";no(exact,n,reason="replacement_not_allowed")  # prior edit must not be printed
n=fixture();n["decisions"][0]["replacement"]="За́мок";no(exact,n)
n=fixture();n["decisions"][1]["replacement"]="";no(exact,n)  # null differs from empty
n=fixture();n["projectionSha256"]="0"*64;no(exact,n)
n=fixture();n["decisions"][0]["segmentIndex"]=0;no(exact,n)  # unlisted authored occurrence
n=fixture();n["decisions"][0]["byteEnd"]=11;no(exact,n)
n=fixture();n["role"]="AUTHOR";no(exact,n)

# Two deferred replacements in one string plus explicit lexical boundary after an emoji prefix.
multi=copy.deepcopy(original)
v0,v1="За́мок","Замо́к"
prefix="🙂, ".encode()
text=(prefix+v0.encode()+b". "+v0.encode()+b"!").decode()
a=len(prefix);b=a+len(v0.encode());c=b+2;d=c+len(v0.encode())
multi["segments"]=[{"segmentIndex":5,"text":text}]
multi["slots"]=[{"segmentIndex":5,"byteStart":k,"byteEnd":l,"allowed":[v0,v1]} for k,l in ((a,b),(c,d))]
body,script=synthetic(multi,[edit_location(multi["slots"],5,(a,b),v1),edit_location(multi["slots"],5,(c,d),v1)])
result=yes(body,script)
assert len(result["decisions"])==2
empty=copy.deepcopy(original)
empty["segments"],empty["slots"]=[],[]
body,script=synthetic(empty,[])
assert yes(body,script)["decisions"]==[]
assert subprocess.run([bin,"--model","weights.onnx"],input=exact,capture_output=True,timeout=4).returncode!=0
print(json.dumps({"readerCrossLanguageExact":True,"orderedEdits":2,"explicitAbstain":1,
                  "negativeCases":negative,"nonAsciiBoundaryAndSameSegmentBatch":True,
                  "emptyProjection":True,"exactRequestSha256":sha(exact),
                  "decisionsSha256":native["decisionsSha256"]}))

# The next stage operates on one detached target at a time. Preserve both the
# neighboring author's mark and an eligible following mark in every view.
def view_case(wire):
    p=subprocess.run([bin,"--check-target-views"],input=wire,capture_output=True,timeout=4)
    assert p.returncode==0 and p.stderr==b"",p.stderr
    return json.loads(p.stdout)

view_source="«За́мок», За́мок і Му́ка."
view_request=copy.deepcopy(original)
view_request["segments"]=[{"segmentIndex":5,"text":view_source}]
raw=view_source.encode()
first=raw.find("За́мок".encode(),raw.index("»".encode()))
second=raw.index("Му́ка".encode())
view_request["slots"]=[
    {"segmentIndex":5,"byteStart":first,"byteEnd":first+len("За́мок".encode()),
     "allowed":["За́мок","Замо́к"]},
    {"segmentIndex":5,"byteStart":second,"byteEnd":second+len("Му́ка".encode()),
     "allowed":["Му́ка","Мука́"]},
]
view_request["projectionSha256"]=projection(view_request)
wire=data(view_request)
receipt=view_case(wire)
assert receipt["requestSha256"]==sha(wire)
for slot,view,expected in zip(view_request["slots"],receipt["views"],
                             ("«За́мок», Замок і Му́ка.","«За́мок», За́мок і Мука."),strict=True):
    assert view=={**{k:slot[k] for k in ("segmentIndex","byteStart","byteEnd")},
                  "viewByteEnd":slot["byteEnd"]-2,"viewSha256":sha(expected.encode())}
bad=copy.deepcopy(view_request)
bad["slots"][0]["byteStart"]+=1
bad["projectionSha256"]=projection(bad)
p=subprocess.run([bin,"--check-target-views"],input=data(bad),capture_output=True,timeout=4)
assert p.returncode==2 and p.stdout==b"" and p.stderr.strip()==b"non_utf8_boundary"
print("detached views preserve protected and neighboring eligible accents")
