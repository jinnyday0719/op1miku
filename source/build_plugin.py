"""Build the Miku synth plugin."""

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory


SOURCE = Path(__file__).resolve().parent
KENNEL = Path(os.environ["KENNEL_DIR"]).resolve()
COMPILER = Path(os.environ["BFIN_BIN"]).resolve()
IMPORTS = {
    "_op1_sound_engine",
    "_op1_file_open",
    "_op1_file_read",
    "_op1_file_seek",
    "_op1_file_close",
    "_op1_engine_word_set",
    "_sq_text",
    "_op1_screen_draw_cached",
}


def compiler():
    os.environ["PATH"] = str(COMPILER) + os.pathsep + os.environ["PATH"]
    sys.path.insert(0, str(KENNEL / "tools/kennel"))
    import pack

    for flag in ("-std=gnu99", "-ffp-contract=off", "-ffunction-sections", "-fdata-sections"):
        if flag not in pack.CFLAGS:
            pack.CFLAGS.append(flag)
    return pack


def build_tx(target):
    pack = compiler()
    target.parent.mkdir(parents=True, exist_ok=True)
    binary, _ = pack.pack_dir(SOURCE.parent / "tx/mikutx", target)
    return {"knl_bytes": len(binary), "knl_sha256": sha256(binary).hexdigest()}


def build(target):
    pack = compiler()
    import reloc
    source = SOURCE / "miku"
    manifest = json.loads((source / "plugin.json").read_text(encoding="utf-8"))
    with TemporaryDirectory() as directory:
        work = Path(directory)
        objects = pack.compile_plugin(source, work)
        _, linker = pack.find_toolchain()
        linked = work / "miku.ro"

        entries = ["-u", "_" + manifest["symbol"], "-u", "_" + manifest["screen"]["symbol"]]
        pack.run(
            [
                linker,
                "-r",
                "--gc-sections",
                *entries,
                "-T",
                str(pack.MERGE_LD),
                *objects,
                pack.libgcc(),
                "-o",
                str(linked),
            ]
        )
        packed, info = pack.pack(manifest, linked.read_bytes(), source)
    header = reloc.parse(packed, api_version=pack.api_version())
    if header["ext"][reloc.EXT_VERSION] != manifest["version"].encode("ascii") + b"\0":
        raise ValueError("The KNL version differs from the manifest")
    if set(header["imports"]) != IMPORTS or info["layout"][".bss"][1] > 1536:
        raise ValueError(f"The KNL imports or permanent RAM changed unexpectedly: {header['imports']} {info['layout']['.bss']}")

    memory_header = (KENNEL / "synth_sdk/kn_mem.h").read_text(encoding="utf-8")
    constants = {
        name: int(value, 16)
        for name, value in re.findall(r"^#define (KN_\w+)\s+(0x[a-fA-F0-9]+)u\b", memory_header, re.M)
    }
    arena = constants["KN_ARENA_HI"] - constants["KN_ARENA_LO"]
    image = header["load_size"] + 3 + len(IMPORTS) * reloc.STUB_SIZE + header["image_align"] - 1
    if image > 100000:
        raise ValueError("Plugin relocation exceeds the 100,000-byte reserve in the combined memory cap")
    overhead = sum(
        constants[name]
        for name in ("KN_ARENA_CORE", "KN_ARENA_RUNTIME", "KN_ARENA_MARGIN", "KN_ARENA_PER_FILE")
    )
    if len(packed) > constants["KN_FILE_MAX"] or image + overhead > arena:
        raise ValueError("The KNL exceeds the SDK file or relocation arena limit")

    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(packed)
    return {
        "knl_sha256": sha256(packed).hexdigest(),
        "knl_bytes": len(packed),
        "knl_file_limit_bytes": constants["KN_FILE_MAX"],
        "resident_bytes": header["load_size"],
        "permanent_bss_bytes": info["layout"][".bss"][1],
        "relocation_arena_bytes": arena,
        "relocation_arena_remaining_bytes": arena - image - overhead,
        "imports": header["imports"],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tx", action="store_true", help="Build the transfer plugin independently")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    filename = "mikutx.knl" if args.tx else "miku.knl"
    target = args.out or SOURCE.parent / "plugins" / filename
    print(json.dumps((build_tx if args.tx else build)(target), indent=2))


if __name__ == "__main__":
    if not sys.flags.utf8_mode:
        os.execv(sys.executable, [sys.executable, "-X", "utf8", *sys.argv])
    main()
