#!/usr/bin/env python3
"""Checks what the docs say against the source, where a script can tell.

  python3 docs/check_docs.py              check this repository
  python3 docs/check_docs.py --root DIR   check another checkout
  python3 docs/check_docs.py --self-test  run each check on a planted fault; every one must be found

Checks:
  - every relative link of every markdown file resolves, including its #anchor
  - every -D<NAME> flag the docs show exists in a CMake file
  - the providers "on by default" (README.md, docs/provider-catalog.md) are those CMake turns on, and
    the flavors table (docs/integrating.md) has those of cmake/VASDKFlavors.cmake
  - the order providers are tried in (docs/reference/engine-config.md) is ProviderCatalog.cpp's
  - the gated models and those whose license must be accepted (docs/models.md) are the manifest's
  - every C function, VASDK_BUILD_ switch and engine config field is named in some doc
It can't tell whether a sentence is true: that takes a reader. Standard library only.
"""

import argparse
import json
import os
import re
import sys

REPOSITORY = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPOSITORY, "skills"))
from check_skills import check_links, read  # noqa: E402

NOT_OURS = {".cxx", ".git", ".gradle", ".pytest_cache", ".venv", "node_modules", "__pycache__"}
PLANS = os.path.join("docs", "plans")   # what was planned then, not what is true now
CMAKE_FILE = re.compile(r"^(CMakeLists\.txt|CMakePresets\.json|.*\.cmake(\.in)?)$")
FLAG = re.compile(r"(?<![\w-])-D([A-Za-z]\w*)(?![\w<])")
# CMake's, a toolchain's and a dependency's own variables
FOREIGN_FLAG = re.compile(r"^(CMAKE_|ANDROID_|FETCHCONTENT_|USE_GNUTLS$|USE_MBEDTLS$)")
SWITCH = re.compile(r"^\s*option\(VASDK_BUILD_(\w+)", re.MULTILINE)
C_FUNCTION = re.compile(r"^VASDK_C_API\b[^;(]*?\b(vasdk_\w+)\(", re.MULTILINE)
PROTO_FIELD = re.compile(r"^\s*(?:repeated |optional )?(?:map<[^>]+>|[\w.]+) ([a-z]\w*) = \d+", re.MULTILINE)

# A provider's switch -> its name in the docs' lists
NAMES = {
    "MINIAUDIO": "MiniAudio", "SILERO_VAD": "Silero VAD", "ENERGY_ZCR_VAD": "energy/ZCR VAD", "TURN1MINI": "turn-1-mini",
    "SMART_TURN_V3": "SmartTurn v3", "PYANNOTE_SPEAKER": "pyannote", "LIPSYNC_NET": "LipSyncNet", "HEADAUDIO": "HeadAudio",
    "MINILM_NLU": "MiniLM", "WHISTLE_STT": "Whistle", "TINYASR": "tinyasr", "POCKET_TTS": "PocketTTS", "NEUTTS": "NeuTTS", "PHONON_TTS": "Phonon",
    "LOCALVQE": "LocalVQE", "RNNOISE": "RNNoise", "VIZANIM": "VizAnim", "LLAMACPP": "llama.cpp", "WHISPERCPP": "whisper.cpp",
    "PARAKEET": "Parakeet", "COHERE_TRANSCRIBE": "Cohere Transcribe", "MOONSHINE_STT": "Moonshine",
    "SUPERTONIC_TTS": "Supertonic", "MOSS_TTS": "MOSS-TTS", "GLINER_NER": "GLiNER", "DEEPGRAMPP_STT": "Deepgram",
    "DEEPGRAMPP_TTS": "Deepgram", "CARTESIAPP_STT": "Cartesia", "CARTESIAPP_TTS": "Cartesia", "FISHAUDIOPP_STT": "Fish Audio",
    "FISHAUDIOPP_TTS": "Fish Audio", "GRADIUMPP_STT": "Gradium", "GRADIUMPP_TTS": "Gradium", "GLADIAPP": "Gladia",
}
SPELLINGS = {"Pocket TTS": "PocketTTS", "miniaudio": "MiniAudio", "Whistle STT": "Whistle"}


def provider_names(switches):
    return {NAMES.get(switch, switch) for switch in switches}


def names_in(listed):
    """The providers of a written list: links and notes in parentheses dropped, "and" read as a comma."""
    listed = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", listed)
    listed = re.sub(r"\([^)]*\)", "", listed)
    names = (re.sub(r"^(and|plus|the) ", "", name.strip(" .`")) for name in re.split(r",| and ", listed))
    return {SPELLINGS.get(name, name) for name in names if name}


def compare(where, said, actual):
    problems = []
    if said - actual:
        problems.append(f"{where}: says {', '.join(sorted(said - actual))}, which the source doesn't")
    if actual - said:
        problems.append(f"{where}: leaves out {', '.join(sorted(actual - said))}")
    return problems


def one(pattern, text, where):
    match = re.search(pattern, text, re.MULTILINE)
    return (match, []) if match else (None, [f"{where}: the statement check_docs.py compares is gone; update the check"])


def check_flags(where, text, cmake_words):
    return [f"{where}: no CMake file has -D{flag}" for flag in sorted(set(FLAG.findall(text)))
            if not flag.endswith("_") and not FOREIGN_FLAG.match(flag) and flag not in cmake_words]


def switches_on(cmake):
    """The switches on by default on a desktop: an option set twice is Android's, then the others'."""
    states = dict(re.findall(r'^\s*option\(VASDK_BUILD_(\w+)\s+"(?:[^"\\]|\\.)*"\s+(ON|OFF)\)', cmake, re.MULTILINE))
    return {switch for switch, state in states.items() if state == "ON"}


def check_defaults(where, text, pattern, cmake):
    match, problems = one(pattern, text, where)
    return problems or compare(f"{where}, on by default", names_in(match.group(1)), provider_names(switches_on(cmake) & set(NAMES)))


def check_flavors(where, text, flavors):
    problems = []
    listed = {name: set(re.search(rf"set\(_vasdk_flavor_{name}([^)]*)\)", flavors).group(1).split()) for name in ("default", "full")}
    for name in ("default", "full"):
        match, missing = one(rf"^\| `{name}` \| ([^|]*) \|", text, where)
        said = re.sub(r"^`default`, plus ", "", match.group(1)) if match else ""
        said = re.sub(r"and the (.*) clients$", r"\1", said)
        switches = {switch for switch in listed[name] if not switch.startswith("$")}
        problems += missing or compare(f"{where}, flavor {name}", names_in(said), provider_names(switches))
    return problems


def check_order(where, text, catalog):
    problems = []
    for stage, interface in (("VAD", "Vad"), ("STT", "Stt"), ("TTS", "Tts"), ("Turn", "va::audio::TurnDetectionProvider")):
        order = re.findall(rf'registry\.add<{interface},[^(]*>\(\s*"([^"]+)"', catalog)
        match, missing = one(rf"^- `id`:.*?\b{stage}: ((?:`[\w-]+`(?:, )?)+)", text, where)
        problems += missing
        if match and re.findall(r"`([\w-]+)`", match.group(1)) != order:
            problems.append(f"{where}: the order of {stage} providers is {', '.join(order)}")
    return problems


def check_model_terms(where, text, manifest):
    problems = []
    for field in ("requires_acceptance", "gated"):
        match, missing = one(rf"^- \*\*`{field}`:\*\*(.*)$", text, where)
        said = {name for name in re.findall(r"`([\w.\-]+)`", match.group(1))} & {model["id"] for model in manifest["models"]} if match else set()
        problems += missing or compare(f"{where}, {field}", said, {model["id"] for model in manifest["models"] if model.get(field)})
    return problems


def check_named(kind, names, docs):
    """Each name is a word of the docs; a C function may be written short, as its family's `_say`."""
    words = set(re.findall(r"\w+", re.sub(r"-D(?=[A-Z])", " ", docs)))
    short = [word for word in re.findall(r"`(_\w+)", docs)]
    return [f"{kind} {name} is in no doc" for name in sorted(set(names))
            if name not in words and not any(name.endswith(suffix) for suffix in short)]


def files(root, wanted):
    for folder, folders, names in os.walk(root):
        folders[:] = [name for name in folders if name not in NOT_OURS and not (folder == root and name.startswith("build"))]
        for name in names:
            if wanted(name):
                yield os.path.join(folder, name)


def check(root):
    def source(*parts):
        return read(os.path.join(root, *parts))

    problems, slug_cache, docs = [], {}, {}
    for path in sorted(files(root, lambda name: name.endswith(".md") or name == ".env.example")):
        where = os.path.relpath(path, root)
        if where.startswith(PLANS) or os.path.join("fixtures", "broken") in where:
            continue
        docs[where] = read(path)
        check_links(path, problems, slug_cache)
    cmake_words = set(re.findall(r"\w+", "\n".join(read(path) for path in files(root, CMAKE_FILE.match))))
    for where, text in docs.items():
        problems += check_flags(where, text, cmake_words)

    switches, catalog_page = source("VASDK_3P_IMPL", "CMakeLists.txt"), os.path.join("docs", "provider-catalog.md")
    problems += check_defaults("README.md", docs["README.md"], r"^On by default: (.*?)\. ", switches)
    problems += check_defaults(catalog_page, docs[catalog_page], r"^Default build options: on are (.*?)\. ", switches)
    integrating = os.path.join("docs", "integrating.md")
    problems += check_flavors(integrating, docs[integrating], source("cmake", "VASDKFlavors.cmake"))
    config_page = os.path.join("docs", "reference", "engine-config.md")
    problems += check_order(config_page, docs[config_page], source("VASDK_3P_IMPL", "ProviderCatalog", "ProviderCatalog.cpp"))
    models = os.path.join("docs", "models.md")
    problems += check_model_terms(models, docs[models], json.loads(source("VASDK_3P_IMPL", "models", "manifest.json")))

    everything = "\n".join(docs.values())
    headers = "\n".join(source("VASDK", "include", "VASDK", "c", name) for name in ("vasdk.h", "vasdk_providers.h"))
    problems += check_named("C function", C_FUNCTION.findall(headers), everything)
    problems += check_named("CMake switch", ["VASDK_BUILD_" + switch for switch in SWITCH.findall(switches)], everything)
    problems += check_named("engine config field",
                            PROTO_FIELD.findall(source("VASDK", "proto", "vasdk", "engine", "engine_config.proto")), everything)
    return problems, len(docs)


def self_test():
    cmake = 'if(ANDROID)\n  option(VASDK_BUILD_LOCALVQE "Echo (GGUF)" OFF)\nelse()\n  option(VASDK_BUILD_LOCALVQE "Echo" ON)\nendif()\n' \
            'option(VASDK_BUILD_NEUTTS "Voice" ON)\noption(VASDK_BUILD_PHONON_TTS "Voice" OFF)\n'
    flavors = "set(_vasdk_flavor_default\n    WHISTLE_STT POCKET_TTS)\nset(_vasdk_flavor_full ${_vasdk_flavor_default}\n    NEUTTS GLADIAPP)"
    table = "| `default` | Whistle STT, Pocket TTS | x |\n| `full` | `default`, plus NeuTTS, and the Gladia clients | y |\n"
    catalog = 'registry.add<Vad, A>("v",\nregistry.add<Stt, A, B>("a",\nregistry.add<Stt, A>("b",\nregistry.add<Tts, A>("t",\n' \
              'registry.add<va::audio::TurnDetectionProvider, A>("u",\n'
    order = "- `id`: in this order. VAD: `v`. STT: `a`, `b`. TTS: `t`. Turn: `u`.\n"
    manifest = {"models": [{"id": "one", "gated": True}, {"id": "two", "requires_acceptance": True}]}
    terms = "- **`requires_acceptance`:** `two`, until `accept_license`.\n- **`gated`:** `one`.\n"
    on = r"^On by default: (.*?)\. "
    right = [check_flags("doc", "-DVASDK_X=ON -DCMAKE_BUILD_TYPE=Release -DVASDK_BUILD_<NAME>=ON", {"VASDK_X"}),
             check_defaults("doc", "On by default: LocalVQE (not on Android) and [NeuTTS](n.md). Rest", on, cmake),
             check_flavors("doc", table, flavors), check_order("doc", order, catalog), check_model_terms("doc", terms, manifest),
             check_named("C function", ["vasdk_turn_say", "vasdk_free"], "`vasdk_free`, `vasdk_turn_text`, `_say`")]
    wrong = {"no CMake file has -DVASDK_Y": check_flags("doc", "-DVASDK_Y=ON", {"VASDK_X"}),
             "says Phonon": check_defaults("doc", "On by default: LocalVQE, NeuTTS and Phonon. Rest", on, cmake),
             "leaves out LocalVQE": check_defaults("doc", "On by default: NeuTTS. Rest", on, cmake),
             "is gone": check_defaults("doc", "Nothing here", on, cmake),
             "flavor full: leaves out Gladia": check_flavors("doc", table.replace(", and the Gladia clients", ""), flavors),
             "the order of STT providers is a, b": check_order("doc", order.replace("`a`, `b`", "`b`, `a`"), catalog),
             "gated: leaves out one": check_model_terms("doc", terms.replace("`one`", "none"), manifest),
             "vasdk_turn_say is in no doc": check_named("C function", ["vasdk_turn_say"], "`vasdk_turn_text`")}
    failed = [f"UNEXPECTED: {problem}" for problems in right for problem in problems]
    failed += [f"MISSED: {fault}" for fault, problems in wrong.items() if not any(fault in problem for problem in problems)]
    print("\n".join(failed) if failed else f"self-test: all {len(wrong)} planted faults found, nothing else")
    return 1 if failed else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", default=REPOSITORY)
    parser.add_argument("--self-test", action="store_true")
    arguments = parser.parse_args()
    if arguments.self_test:
        return self_test()
    problems, count = check(os.path.abspath(arguments.root))
    print("\n".join(problems + [f"{len(problems)} problem(s) in the docs"]) if problems else f"docs ok: {count} files checked")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
