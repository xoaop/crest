"""
Crest compiler test runner.

Discovers direct children of test/pass/ and test/fail/, passes each
(file or directory) to `crest build`.  Pass/fail is determined by path.

Directives (in source as  // @name value  comments):
    // @skip              Skip this test (e.g. multi-file helper)
    // @run               Link .o → .exe with clang++, run it; non-zero exit → FAIL
    // @error "fragment"  For fail tests: compiler output must contain this
    // @link-c <file>     Compile <file> with cc and link it in (C ABI tests)
    // @static-lib        Build a .a, link @link-c driver against it, run it
    // @shared-lib        Build a .so/.dylib, link @link-c driver against it, run it

Fail tests are judged strictly: a compiler crash (assert/panic/segfault)
is never "the expected error".  Crash classification lives in oracle.py,
shared with fuzz.py.
"""

import subprocess
import pathlib
import sys
import re
import os
import shutil

import oracle

CREST = oracle.default_crest()
CLANG = "clang++"
C_COMPILER = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
RUN_DIR = os.path.join(SCRIPT_DIR, "build_test")


def clean_dir(path):
    """Remove all files in a directory."""
    if os.path.isdir(path):
        for f in os.listdir(path):
            filepath = os.path.join(path, f)
            for _ in range(3):
                try:
                    os.remove(filepath)
                    break
                except PermissionError:
                    import time
                    time.sleep(0.1)
            else:
                raise PermissionError(f"could not remove stale test output: {filepath}")
    else:
        os.makedirs(path, exist_ok=True)


def parse_directives(text):
    """Extract // @key value directives from source text."""
    directives = {}
    for line in text.splitlines():
        m = re.match(r"\s*//\s*@([\w-]+)\s*(.*)", line)
        if not m:
            continue
        key, raw_val = m.group(1), m.group(2).strip()
        if key in ("pass", "fail", "run", "skip", "static-lib", "shared-lib"):
            directives[key] = True
        elif key in ("error", "link-c"):
            directives[key] = raw_val.strip('"').strip("'")
    return directives


def collect_directives(item):
    """Collect directives from all .cst files under `item` (file or dir)."""
    files = sorted(item.rglob("*.cst")) if item.is_dir() else [item]
    result = {}
    for f in files:
        d = parse_directives(f.read_text(encoding="utf-8"))
        if "link-c" in d:
            # 相对 .cst 所在目录解析，测试目录可整体移动
            d["link-c"] = str((f.parent / d["link-c"]).resolve())
        result.update(d)
    return result, files


def error_count_of(output):
    """Parse the compiler's own `N error(s), M warning(s) found` tally.

    Returns N, or None if the summary line is absent.  Matching this
    summary (rather than a bare `"error" in output`) is what stops a
    crash traceback that happens to contain the word from counting as a
    clean diagnostic.
    """
    m = re.search(r"^\s*(\d+)\s+error\(s\)", output, re.MULTILINE)
    return int(m.group(1)) if m else None


def lib_stem(item):
    """Library name stem: crest derives it from the main source file stem."""
    return entry_source(item).stem


def entry_source(item):
    """Pick the root source file for a test item.

    Single-file items are passed through.  Directory tests keep fixtures next
    to the entry; the entry is the direct child .cst carrying the @pass/@fail
    directive (or the only direct child .cst).
    """
    if item.is_file():
        return item

    direct = sorted(
        p for p in item.iterdir() if p.is_file() and p.suffix == ".cst"
    )
    marked = [
        p for p in direct
        if re.search(r"//\s*@(pass|fail)\b", p.read_text(encoding="utf-8"))
    ]
    if len(marked) == 1:
        return marked[0]
    if len(direct) == 1:
        return direct[0]
    for preferred in ("main.cst", "1.cst", "a.cst"):
        candidate = item / preferred
        if candidate in direct:
            return candidate
    return direct[0] if direct else item


def link_consumer(item, directives, lib_kind):
    """Compile the @link-c driver and link it against the built library.

    Returns (exe_path, error_message); exactly one is None.
    """
    link_c = directives.get("link-c")
    if not link_c:
        return None, f"@{lib_kind} needs @link-c (a C driver with main)"

    c_obj = os.path.join(RUN_DIR, pathlib.Path(link_c).stem + ".o")
    comp = subprocess.run(
        [C_COMPILER, "-c", link_c, "-o", c_obj],
        capture_output=True, text=True,
    )
    if comp.returncode != 0:
        return None, f"C compile error ({link_c}):\n{comp.stderr[:300]}"

    exe_path = os.path.join(RUN_DIR, "test.exe")
    link = subprocess.run(
        [C_COMPILER, c_obj, "-L", RUN_DIR, "-l" + lib_stem(item), "-o", exe_path],
        capture_output=True, text=True,
    )
    if link.returncode != 0:
        return None, f"link against the library failed:\n{link.stderr[:300]}"

    return exe_path, None


def library_run_env(lib_kind):
    """Shared libraries are located at runtime via the loader search path."""
    env = dict(os.environ)
    if lib_kind != "shared-lib":
        return env

    if sys.platform == "darwin":
        key = "DYLD_LIBRARY_PATH"
    elif os.name == "nt":
        key = "PATH"
    else:
        key = "LD_LIBRARY_PATH"

    env[key] = RUN_DIR + os.pathsep + env.get(key, "")
    return env


def run_and_judge(exe_path, env=None):
    """Run the linked executable; returns (returncode, failure_message)."""
    try:
        run_result = subprocess.run(
            [exe_path], capture_output=True, text=True, errors="replace", env=env, timeout=30,
        )
    except subprocess.TimeoutExpired:
        return 1, "runtime timeout after 30 seconds"
    except OSError as exc:
        return 1, f"failed to start test executable: {exc}"
    if run_result.returncode == 0:
        return 0, None

    rverdict, rreason = oracle.judge(
        run_result.returncode,
        (run_result.stdout or "") + (run_result.stderr or ""))

    msg = f"runtime exit code {run_result.returncode}"
    if rverdict != oracle.OK:
        msg += f" [{rreason}]"
    msg += f"\n  stdout: {run_result.stdout[:300]}"
    msg += f"\n  stderr: {run_result.stderr[:300]}"
    return run_result.returncode, msg


def build_failure(rc, output, timed_out, is_fail, directives, src):
    """Return a failure reason, or None if the compiler met the case's contract."""
    verdict, reason = oracle.judge(rc, output, timed_out)
    if verdict != oracle.OK:
        return f"compiler {verdict.lower()}: {reason}"
    if rc is None:
        return "compiler did not start"
    if rc != (1 if is_fail else 0):
        return f"unexpected compiler exit code {rc}"
    errors = error_count_of(output)
    if is_fail:
        if not errors:
            return "expected a nonzero compiler error summary"
        if "error" in directives and directives["error"] not in output:
            return f"expected error '{directives['error']}' not found"
        return None
    if errors:
        return f"compilation had {errors} error(s)"

    if directives.get("static-lib"):
        name = f"lib{src.stem}.a"
    elif directives.get("shared-lib"):
        name = f"lib{src.stem}" + (".dylib" if sys.platform == "darwin" else ".so")
    elif directives.get("run"):
        name = src.stem + ".o"
    else:
        name = src.stem + (".exe" if os.name == "nt" else "")
    artifact = pathlib.Path(RUN_DIR) / name
    if not artifact.is_file() or artifact.stat().st_size == 0:
        return f"missing or empty build output: {name}"
    return None


def main():
    if not os.path.exists(CREST):
        print(f"error: {CREST} not found in project root")
        sys.exit(1)

    if shutil.which(CLANG) is None:
        print(f"error: {CLANG} not found in PATH")
        sys.exit(1)

    passed = 0
    failed = 0
    failures = []

    for category in ("pass", "fail"):
        cat_dir = pathlib.Path("test") / category
        if not cat_dir.exists():
            continue

        for item in sorted(cat_dir.iterdir()):
            directives, cst_files = collect_directives(item)

            if directives.get("skip"):
                print(f"  [SKIP] {item}")
                continue

            if directives.get("link-c") and C_COMPILER is None:
                print(f"  [SKIP] {item}  (no C compiler for @link-c)")
                continue

            lib_kind = None
            if directives.get("static-lib"):
                lib_kind = "static-lib"
            elif directives.get("shared-lib"):
                lib_kind = "shared-lib"

            # 库测试要用 C 驱动链接成品库：MSVC 目标的 .lib 名字和 GNU -l 规则对不上
            if lib_kind and os.name == "nt":
                print(f"  [SKIP] {item}  (library tests need a GNU target)")
                continue

            is_fail = (category == "fail")

            build_extra = []
            if lib_kind == "static-lib":
                build_extra.append("-static-lib")
            elif lib_kind == "shared-lib":
                build_extra.append("-shared")
            elif directives.get("run") and not is_fail:
                # The runner links these objects below, including any C driver.
                build_extra.append("-c")

            # Always output to test/build_test/ to avoid polluting project root
            clean_dir(RUN_DIR)
            src = entry_source(item)
            rc, combined, timed_out = oracle.run_compiler(
                CREST, oracle.build_args(src, RUN_DIR, build_extra), timeout=60)

            reason = build_failure(rc, combined, timed_out, is_fail, directives, src)
            if reason:
                print(f"  [FAIL] {item}  ({reason})")
                failed += 1
                failures.append((str(item),
                    f"{reason}\n"
                    f"  output: {oracle.tail(combined, 400)}"))
                clean_dir(RUN_DIR)
                continue

            if is_fail:
                print(f"  [PASS] {item}  (error as expected)")
                passed += 1
            else:
                if lib_kind:
                    exe_path, err_msg = link_consumer(item, directives, lib_kind)
                    if err_msg:
                        print(f"  [FAIL] {item}  ({lib_kind})")
                        failed += 1
                        failures.append((str(item), err_msg))
                        clean_dir(RUN_DIR)
                        continue

                    rc_run, msg = run_and_judge(exe_path, library_run_env(lib_kind))
                    if rc_run != 0:
                        print(f"  [FAIL] {item}  (exited {rc_run})")
                        failed += 1
                        failures.append((str(item), msg))
                    else:
                        print(f"  [PASS] {item}")
                        passed += 1

                    clean_dir(RUN_DIR)
                elif directives.get("run"):
                    exe_path = os.path.join(RUN_DIR, "test.exe")

                    link_c = directives.get("link-c")
                    if link_c:
                        c_obj = os.path.join(RUN_DIR, pathlib.Path(link_c).stem + ".o")
                        comp = subprocess.run(
                            [C_COMPILER, "-c", link_c, "-o", c_obj],
                            capture_output=True, text=True,
                        )
                        if comp.returncode != 0:
                            print(f"  [FAIL] {item}  (C compile failed)")
                            failed += 1
                            failures.append((str(item),
                                f"C compile error ({link_c}):\n{comp.stderr[:300]}"))
                            clean_dir(RUN_DIR)
                            continue

                    obj_files = [os.path.join(RUN_DIR, f)
                                 for f in os.listdir(RUN_DIR) if f.endswith(".o")]
                    if not obj_files:
                        print(f"  [FAIL] {item}  (no .o files)")
                        failed += 1
                        failures.append((str(item), f"no .o files in {RUN_DIR}"))
                        continue

                    link_cmd = [CLANG] + obj_files + ["-o", exe_path]
                    # 老 glibc（< 2.34）把 dlopen 放在 libdl；std 的 dynlib 依赖它
                    if sys.platform.startswith("linux"):
                        link_cmd.append("-ldl")
                    link = subprocess.run(
                        link_cmd,
                        capture_output=True, text=True,
                    )
                    if link.returncode != 0:
                        print(f"  [FAIL] {item}  (link failed)")
                        failed += 1
                        failures.append((str(item), f"link error:\n{link.stderr[:300]}"))
                        clean_dir(RUN_DIR)
                        continue

                    rc_run, msg = run_and_judge(exe_path)
                    if rc_run != 0:
                        print(f"  [FAIL] {item}  (exited {rc_run})")
                        failed += 1
                        failures.append((str(item), msg))
                    else:
                        print(f"  [PASS] {item}")
                        passed += 1

                    clean_dir(RUN_DIR)
                else:
                    print(f"  [PASS] {item}")
                    passed += 1

    print()
    print(f"  {passed} passed, {failed} failed")

    if failures:
        print()
        print("--- failures ---")
        for name, msg in failures:
            print(f"\n  [{name}]")
            for line in msg.splitlines():
                print(f"    {line}")

    clean_dir(RUN_DIR)
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
