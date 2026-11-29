#!/usr/bin/env python3
"""Extract ordered regex tables C++ and regression cases from a pinned ipa-uk checkout."""
import ast
import importlib.util
import json
import re
import sys
from pathlib import Path

root = Path(sys.argv[1])
output = Path(sys.argv[2])
reference = root / "ipa_uk/__init__.py"
source = ast.parse(reference.read_text())
fn = next(x for x in source.body if isinstance(x, ast.FunctionDef) and x.name == "ipa")
ns = {"ACUTE": "\u0301", "GRAVE": "\u0300"}
for node in fn.body:
    if isinstance(node, ast.AnnAssign):
        ns[node.target.id] = eval(compile(ast.Expression(node.value), "<rule>", "eval"), {}, ns)
    if isinstance(node, ast.Assign) and getattr(node.targets[0], "id", "") in (
            "perm_syl_onset", "voiced_obstruent", "orthographic_replacements"):
        ns[node.targets[0].id] = eval(compile(ast.Expression(node.value), "<rule>", "eval"), {}, ns)
loop = next(x for x in fn.body if isinstance(x, ast.For))

def val(x):
    return eval(compile(ast.Expression(x), "<rule>", "eval"), {}, ns)

def replacement(text):
    return re.sub(r"\\([0-9])", lambda m: "$" + m[1], text)

rules = dict(ORTHOGRAPHY=list(ns["orthographic_replacements"].items()),
             LETTERS=[p for row in ns["phonetic_chars_map"] for p in row.items()],
             BEFORE_VOICING=[], VOICING=[], AFTER_VOICING=[], AFTER_ONSET=[])
partition = "BEFORE_VOICING"
for node in loop.body:
    if isinstance(node, ast.For) and ast.unparse(node.iter) == "voicing.items()":
        rules["VOICING"] = [(key + "(" + ns["voiced_obstruent"] + "+)", value + r"\1")
                            for key, value in ns["voicing"].items()]
        partition = "AFTER_VOICING"
    if isinstance(node, ast.Assign):
        call = node.value
        if not isinstance(call, ast.Call):
            continue
        if ast.unparse(call.func) == "pattern.sub":
            partition = "AFTER_ONSET"
        if ast.unparse(call.func) == "re.compile":
            onset = val(call.args[0])
        if ast.unparse(call.func) != "re.sub":
            continue
        pattern, dest = map(val, call.args[:2])
        if pattern in ("'", "([aɛiɪuɔ])([ˈˌ])"):
            continue
        rules[partition].append((pattern, dest))

def lit(s):
    return json.dumps(s, ensure_ascii=False)

with (output / "src/ipa_rules.inc").open("w") as f:
    f.write("// Ordered rules from ipa-uk at 3faf05ec50fd4880965b6c76f8e479a4f82117f5.\n")
    f.write("// Copyright 2022 lang-uk, MIT. See LICENSE-ipa-uk.txt.\n")
    f.write("// Regenerate only from the pinned upstream source via tools/generate_reference.py.\n\n")
    for name, pairs in rules.items():
        f.write(f"constexpr std::pair<std::string_view, std::string_view> {name}[] = {{\n")
        for pattern, dest in pairs:
            f.write(f'    {{R"RX({pattern})RX", {lit(replacement(dest))}}},\n')
        f.write("};\n\n")
    f.write(f'constexpr std::string_view ONSET = R"RX({onset})RX";\n')
    f.write('constexpr std::string_view PERMANENT_ONSETS[] = {\n')
    for s in sorted(ns["perm_syl_onset"]):
        f.write("    " + lit(s) + ",\n")
    f.write("};\n")

spec = importlib.util.spec_from_file_location("ipa_uk", reference)
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
cases = set()
for path in (root / "tests").glob("*.py"):
    for n in ast.walk(ast.parse(path.read_text())):
        if not (isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id == "ipa"):
            continue
        if not n.args or not isinstance(n.args[0], ast.Constant) or not isinstance(n.args[0].value, str):
            continue
        cases.add(n.args[0].value)
cases.update(["", "\u00A0", " \\tПриві́т,\tце\nУкраї́на! ", "п'ять п’ять пʼять", "роз-два",
              "Це переві́рка українського озвучення.", "English 123 — і Україна.",
              "Ґанок, Київ, пів'яблука", "Довгий—тире… Нѐйробіоло́гія!", "😀тест🧪",
              "Слово—перед тире; #ось так", "вчораʼ, сьогодні’ і завтра'."])
cases = sorted(cases)
with (output / "fixtures/ipa-reference.tsv").open("w") as f:
    print("# Generated against ipa-uk 3faf05ec50fd4880965b6c76f8e479a4f82117f5, check_accent=False", file=f)
    for text in cases:
        def escaped(s):
            return s.replace("\\", "\\\\").replace("\n", "\\n").replace("\t", "\\t").replace("\r", "\\r")
        print(escaped(text), escaped(mod.ipa(text)), sep="\t", file=f)
