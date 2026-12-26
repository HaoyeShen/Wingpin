"""在独立的 Windows 测试桌面运行 Wingpin 原生验收，并记录实际采集后端。"""

import argparse
import contextlib
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


SAMPLES = 20
LATENCY_TARGET_MS = 20
LATENCY_TARGETS_MS = (10, 20, 50)
LANES = ("background", "webrtc")
WGC_WAIT_BUDGETS = (8, 12, 20)
CHILD_LAUNCHER = """
import subprocess
import sys
if sys.stdin.buffer.read(1) != b'+':
    raise SystemExit(1)
raise SystemExit(subprocess.call(sys.argv[1:], stdin=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW))
"""
WGC_OPEN = re.compile(
    r"wgc diag: open ok driver=(\S+) opt=([01]) outer=([01]) arrived_ev=([01]) session3=([01])"
    r" adapter=(.*?) size=(\d+x\d+) vendor=(0x[0-9a-fA-F]+) device=(0x[0-9a-fA-F]+) software=(-1|0|1)"
)
WGC_WAIT = re.compile(
    r"wgc diag: wait experiment mode=(poll|event) budget_ms=(\d{1,3}) pool=(\d{1,3}) event_slice_ms=(\d{1,3})"
)
WGC_CALLBACKS = re.compile(r"wgc diag: FrameArrived callbacks_observed=(\d{1,20})")


class BasicJobLimits(ctypes.Structure):
    _fields_ = [
        ("process_time", ctypes.c_int64), ("job_time", ctypes.c_int64), ("flags", wintypes.DWORD),
        ("min_working_set", ctypes.c_size_t), ("max_working_set", ctypes.c_size_t),
        ("process_limit", wintypes.DWORD), ("affinity", ctypes.c_size_t),
        ("priority", wintypes.DWORD), ("schedule", wintypes.DWORD),
    ]


class ExtendedJobLimits(ctypes.Structure):
    _fields_ = [("basic", BasicJobLimits), ("io_counters", ctypes.c_uint64 * 6),
                ("memory_limits_and_peaks", ctypes.c_size_t * 4)]


@contextlib.contextmanager
def owned_job():
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateJobObjectW.argtypes = (ctypes.c_void_p, wintypes.LPCWSTR)
    kernel.CreateJobObjectW.restype = wintypes.HANDLE
    kernel.SetInformationJobObject.argtypes = (wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD)
    kernel.AssignProcessToJobObject.argtypes = (wintypes.HANDLE, wintypes.HANDLE)
    kernel.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = (wintypes.HANDLE,)
    job = kernel.CreateJobObjectW(None, None)
    if not job:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        limits = ExtendedJobLimits()
        limits.basic.flags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if not kernel.SetInformationJobObject(job, 9, ctypes.byref(limits), ctypes.sizeof(limits)):
            raise ctypes.WinError(ctypes.get_last_error())

        def attach(pid):
            process = kernel.OpenProcess(0x0101, False, pid)  # PROCESS_SET_QUOTA | PROCESS_TERMINATE
            if not process:
                raise ctypes.WinError(ctypes.get_last_error())
            try:
                if not kernel.AssignProcessToJobObject(job, process):
                    raise ctypes.WinError(ctypes.get_last_error())
            finally:
                kernel.CloseHandle(process)

        yield attach
    finally:
        kernel.CloseHandle(job)


def native_amd64():
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.GetCurrentProcess.restype = wintypes.HANDLE
    query = getattr(kernel, "IsWow64Process2", None)
    if query is None:
        return False
    query.argtypes = (wintypes.HANDLE, ctypes.POINTER(wintypes.USHORT), ctypes.POINTER(wintypes.USHORT))
    query.restype = wintypes.BOOL
    process, native = wintypes.USHORT(), wintypes.USHORT()
    return bool(query(kernel.GetCurrentProcess(), ctypes.byref(process), ctypes.byref(native)) and
                process.value == 0 and native.value == 0x8664)


def session_protocol():
    wts = ctypes.WinDLL("wtsapi32", use_last_error=True)
    wts.WTSQuerySessionInformationW.argtypes = (wintypes.HANDLE, wintypes.DWORD, ctypes.c_int,
                                                 ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(wintypes.DWORD))
    wts.WTSQuerySessionInformationW.restype = wintypes.BOOL
    wts.WTSFreeMemory.argtypes = (ctypes.c_void_p,)
    wts.WTSFreeMemory.restype = None
    buffer, size = ctypes.c_void_p(), wintypes.DWORD()
    if not wts.WTSQuerySessionInformationW(None, 0xffffffff, 16, ctypes.byref(buffer), ctypes.byref(size)):
        return None
    try:
        if buffer and size.value >= ctypes.sizeof(wintypes.USHORT):
            return ctypes.cast(buffer, ctypes.POINTER(wintypes.USHORT)).contents.value
        return None
    finally:
        wts.WTSFreeMemory(buffer)


def child_environment(folder):
    env = {name: os.environ[name] for name in ("SystemRoot", "WINDIR", "ComSpec", "SystemDrive")
           if name in os.environ}
    system_root = env.get("SystemRoot") or env.get("WINDIR")
    if not system_root:
        raise OSError("缺少 Windows 系统目录")
    env["PATH"] = str(Path(system_root) / "System32")
    profile = folder / "profile"
    for name, path in (("USERPROFILE", profile), ("APPDATA", profile / "AppData" / "Roaming"),
                       ("LOCALAPPDATA", profile / "AppData" / "Local"), ("TEMP", folder / "temp")):
        path.mkdir(parents=True, exist_ok=True)
        env[name] = str(path)
    env["TMP"] = env["TEMP"]
    return env


def run_child(command, folder, env, output, errors, timeout):
    child = None
    try:
        with owned_job() as attach:
            # 原生子进程在启动器加入专属 Job 之前不会启动。
            launcher = [sys.executable, "-I", "-B", "-X", "utf8", "-c", CHILD_LAUNCHER]
            child = subprocess.Popen([*launcher, *command], cwd=folder, env=env,
                                     stdin=subprocess.PIPE, stdout=output, stderr=errors,
                                     creationflags=subprocess.CREATE_NO_WINDOW)
            attach(child.pid)
            with child.stdin:
                child.stdin.write(b"+")
            return child.wait(timeout=timeout)
    finally:
        if child is not None:
            if not child.stdin.closed:
                child.stdin.close()
            if child.poll() is None:
                child.kill()
                child.wait(timeout=10)


def load_report(path):
    try:
        result = json.loads(path.read_text(encoding="utf-8-sig"))
        return result if isinstance(result, dict) else {}
    except (OSError, ValueError):
        return {}


def wgc_evidence(errors):
    opens, messages = [], {}
    waits, callbacks = [], []
    errors.seek(0)
    for raw in errors:
        line = raw.decode("utf-8", errors="replace").strip()
        match = WGC_OPEN.fullmatch(line)
        if match:
            driver, opt, outer, arrived, session3, name, size, vendor, device, software = match.groups()
            entry = {"driver": driver, "opt": opt == "1", "outer": outer == "1", "arrived_event": arrived == "1",
                     "session3": session3 == "1", "adapter": name, "size": size, "vendor_id": int(vendor, 16),
                     "device_id": int(device, 16), "software": None if software == "-1" else software == "1"}
            if entry not in opens:
                opens.append(entry)
        elif match := WGC_WAIT.fullmatch(line):
            mode, budget, pool, event_slice = match.groups()
            entry = {"mode": mode, "budget_ms": int(budget), "pool_size": int(pool), "event_slice_ms": int(event_slice)}
            if entry not in waits:
                waits.append(entry)
        elif match := WGC_CALLBACKS.fullmatch(line):
            callbacks.append(int(match[1]))
        elif line.startswith("wgc diag:"):
            name = line[len("wgc diag:"):].strip()[:200]
            if name in messages or len(messages) < 20:
                messages[name] = messages.get(name, 0) + 1
    return {"opens": opens, "diagnostics": messages, "wait_experiments": waits, "callbacks_observed": callbacks}


def latency_evidence(native, backend):
    lanes = {}
    for name in LANES:
        lane = native.get(name)
        lane = lane if isinstance(lane, dict) else {}
        lanes[name] = {key: lane[key] for key in ("attempts", "passed", "under_10_ms", "under_20_ms", "under_50_ms",
                       "e2e_p50_ms", "e2e_p95_ms", "e2e_max_ms", "capture_backend_counts") if key in lane}

    def matches(lane):
        counts = lane.get("capture_backend_counts")
        return (lane.get("attempts") == SAMPLES and lane.get("passed") == SAMPLES and isinstance(counts, dict)
                and counts.get(backend) == SAMPLES and all(count == 0 for name, count in counts.items()
                                                          if name != backend))

    def under_limit(ms):
        return (native.get(f"met_{ms}_ms_all_samples") is True and
                all(lane.get("attempts") == SAMPLES and lane.get("passed") == SAMPLES
                    and lane.get(f"under_{ms}_ms") == SAMPLES for lane in lanes.values()))

    return {
        "required_backend": backend,
        "backend_verified": (native.get("required_capture_backend") == backend
                             and native.get("met_required_capture_backend_all_samples") is True
                             and all(matches(lane) for lane in lanes.values())),
        "under_10_ms_verified": under_limit(10),
        "under_20_ms_verified": under_limit(20),
        "under_50_ms_verified": under_limit(50),
        **lanes,
    }


def run_case(bin_dir, folder, exe, arguments=(), *, report_name=None, pass_marker=None, backend=None,
             strict=False, latency_target_ms=LATENCY_TARGET_MS, wgc_wait=None, texture_adapter=None, timeout=120):
    if strict and latency_target_ms not in LATENCY_TARGETS_MS:
        raise ValueError(f"不支持的延迟目标：{latency_target_ms}")
    folder.mkdir()
    result = {"status": "not_run"}
    executable = bin_dir / exe
    if not executable.is_file():
        result["reason"] = f"缺少 {exe}"
        return result

    native_dir = folder / "native"
    args = [str(native_dir) if part == "{out}" else part for part in arguments]
    if backend:
        args += ["--require-capture-backend", backend]
    if strict:
        args += [f"--require-under-{latency_target_ms}-ms"]
    stdout = folder / "stdout.txt"
    try:
        env = child_environment(folder)
        env.pop("WPIN_WGC_WAIT_MODE", None)
        env.pop("WPIN_WGC_WAIT_MS", None)
        env.pop("WPIN_BENCH_DXGI_ADAPTER", None)
        if texture_adapter and exe == "wpin_capture_microbench.exe":
            env["WPIN_BENCH_DXGI_ADAPTER"] = texture_adapter
        if wgc_wait is not None:
            mode, budget = wgc_wait
            env.update(WPIN_CAPTURE_BACKEND="wgc", WPIN_WGC_DIAG="1", WPIN_WGC_OPT="0",
                       WPIN_WGC_WAIT_MODE=mode, WPIN_WGC_WAIT_MS=str(budget))
        with contextlib.ExitStack() as stack:
            output = stack.enter_context(stdout.open("wb"))
            if wgc_wait is not None:
                errors = stack.enter_context(tempfile.TemporaryFile(dir=env["TEMP"]))
            else:
                errors = stack.enter_context((folder / "stderr.txt").open("wb"))
            try:
                result["exit_code"] = run_child([str(executable), *args], folder, env, output, errors, timeout)
                result["status"] = "failed"
            except subprocess.TimeoutExpired:
                result.update(status="timeout", reason=f"超过 {timeout} 秒，已请求清理本项进程树")
            finally:
                if wgc_wait is not None:
                    result["wgc"] = wgc_evidence(errors)
    except OSError as error:
        result.update(status="failed", reason=f"无法运行测试或建立进程隔离：{error}")

    if report_name or not pass_marker:
        native = load_report(native_dir / report_name if report_name else stdout)
        if not native:
            result.setdefault("reason", "缺少有效的原生 JSON 报告")
        else:
            native_path = native_dir / report_name if report_name else stdout
            result["native_report"] = native_path.relative_to(folder.parent).as_posix()
        accepted = native.get("ok") is True
        if report_name == "e2e_report.json":
            # The unflagged E2E executable reports checks individually rather than an overall JSON flag.
            accepted = native.get("password_table_redacted") is True
            result["password_table_redacted"] = accepted
        if "phase" in native:
            result["phase"] = native["phase"]
        if backend:
            latency = latency_evidence(native, backend)
            result["latency"] = latency
            accepted = accepted and latency["backend_verified"] and (
                not strict or latency[f"under_{latency_target_ms}_ms_verified"])
        if wgc_wait is not None:
            mode, budget = wgc_wait
            evidence = result.setdefault("wgc", {})
            waits, opens = evidence.get("wait_experiments", []), evidence.get("opens", [])
            event = mode == "event"
            event_slices = (3, 4) if event else (0,)
            verified = bool(waits and opens) and all(
                wait["mode"] == mode and wait["budget_ms"] == budget and wait["pool_size"] == 2
                and wait["event_slice_ms"] in event_slices for wait in waits
            ) and all(not session["opt"] and session["arrived_event"] == event for session in opens)
            evidence["wait_experiment_verified"] = verified
            accepted = accepted and verified
            if not verified:
                result.setdefault("reason", "原生诊断未证明 WGC 使用了指定的等待模式和预算")
        if exe == "wpin_capture_microbench.exe":
            result["texture_readback"] = native.get("texture_readback", {})
        if exe == "wpin_h264_adapter_probe.exe":
            capability = {key: native[key] for key in (
                "status", "scope", "mft_enum2_available", "expected_adapter_match_count",
                "encoder_activated", "encoding_measured", "adapters") if key in native}
            result["hardware_encoder_capability"] = capability
            accepted = (capability.get("status") == "hardware_candidates"
                        and capability.get("scope") == "enumeration_capability_only"
                        and capability.get("expected_adapter_match_count") == 1
                        and capability.get("encoding_measured") is False)
        if exe == "Wingpin.exe":
            result["capabilities"] = {key: native.get(key) for key in ("wgc_available", "per_app_audio_supported",
                                      "gfx_backend", "hotkey_conflict_test", "screenshots")}
            accepted = accepted and native.get("screenshots") == 55
    else:
        accepted = stdout.is_file() and pass_marker in stdout.read_text(encoding="utf-8", errors="replace")
    if result.get("exit_code") == 0 and accepted:
        result["status"] = "passed"
    if result["status"] == "failed" and "reason" not in result:
        result["reason"] = "原生测试或验收条件未通过"
    return result


def adapter_evidence(cases, expected, wgc_case_names=()):
    def matches(name):
        return isinstance(name, str) and name.strip().casefold() == expected.strip().casefold()

    texture = cases["capture_microbench"].get("texture_readback")
    texture = texture if isinstance(texture, dict) else {}
    luid = texture.get("adapter_luid")
    sources = {"texture_readback": (
        texture.get("ok") is True and texture.get("same_pixels") is True
        and texture.get("driver") == "D3D11-HARDWARE" and texture.get("software_adapter") is False
        and matches(texture.get("adapter")) and matches(texture.get("requested_adapter"))
        and texture.get("adapter_selection") == "explicit" and texture.get("adapter_binding_verified") is True
        and isinstance(luid, dict) and set(luid) == {"high_part", "low_part"}
        and luid == texture.get("requested_adapter_luid"))}
    for name in wgc_case_names:
        case = cases[name]
        evidence = case.get("wgc", {})
        opens = evidence.get("opens", [])
        sources[name] = bool(
            case.get("latency", {}).get("backend_verified") is True
            and evidence.get("wait_experiment_verified", True) is True and opens and all(
                entry["driver"] == "HARDWARE" and entry["software"] is False and matches(entry["adapter"])
                for entry in opens))
    return {"expected_name": expected or None, "observed_name_matches": sources if expected else None,
            "required_source": "texture_readback",
            "status": "matched" if expected and sources["texture_readback"] else "unverified",
            "physical_identity": "operator_verification_required"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", type=Path, required=True, help="包含原生测试与 Wingpin 的目录")
    parser.add_argument("--out", type=Path, required=True, help="尚不存在的报告目录")
    parser.add_argument("--expected-adapter", default="", help="4K 纹理读回所用的 DXGI 设备全名")
    parser.add_argument("--wgc-wait-ms", type=int, choices=WGC_WAIT_BUDGETS,
                        help="启用等预算的 WGC 轮询与事件诊断")
    parser.add_argument("--latency-target-ms", type=int, choices=LATENCY_TARGETS_MS, default=LATENCY_TARGET_MS,
                        help="两条严格延迟链路的端到端阈值（毫秒），默认 20")
    parser.add_argument("--confirm-isolated-desktop", action="store_true",
                        help="确认此桌面专供测试，允许测试夹具获取焦点及使用合成输入")
    args = parser.parse_args()
    if not args.confirm_isolated_desktop:
        parser.error("必须使用 --confirm-isolated-desktop 确认当前桌面专供测试")
    if sys.platform != "win32" or not native_amd64():
        parser.error("原生验收需要 Windows x64 和原生 x64 Python")
    ver = sys.getwindowsversion()
    major, minor, build = ver.platform_version
    if ver.product_type != 1 or (major, minor) != (10, 0):
        parser.error("此验收矩阵需要 Windows 10 或 Windows 11 客户端")
    windows = "Windows 11" if build >= 22000 else "Windows 10"
    bin_dir, out = args.bin.resolve(), args.out.resolve()
    if not bin_dir.is_dir():
        parser.error("--bin 必须是现有目录")
    if out == bin_dir or bin_dir in out.parents:
        parser.error("--out 必须在二进制目录之外")
    try:
        out.mkdir(parents=True, exist_ok=False)
    except OSError as error:
        parser.error(f"无法创建新的 --out：{error}")

    protocol = session_protocol()
    remote_metric = bool(ctypes.WinDLL("user32").GetSystemMetrics(0x1000))  # SM_REMOTESESSION
    latency_target_ms = args.latency_target_ms
    cases = {}
    report = {"environment": {"windows": windows, "os_build": build, "native_arch": "AMD64",
                              "wts_client_protocol": protocol, "remote_session_metric": remote_metric,
                              "isolated_desktop_confirmed": True},
              "cases": cases, "per_app_audio_isolation_tested": False,
              "latency_target_ms": latency_target_ms, "status": "running"}
    report_path = out / "acceptance_report.json"

    def save():
        report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    latency = ("--latency", "--out", "{out}")
    expected_adapter = args.expected_adapter.strip()
    matrix = [
        ("windows_boundary", "test_windows_boundary.exe", (), {"pass_marker": "PASS test_windows_boundary"}),
        ("hub_mcp", "test_ecu_hub_mcp.exe", (), {"pass_marker": "PASS test_ecu_hub_mcp"}),
        ("security_guard", "security_guard_test.exe", (str(bin_dir / "wpin_fixture.exe"),), {}),
        ("capture_microbench", "wpin_capture_microbench.exe", (), {"texture_adapter": expected_adapter}),
        ("latency_default", "wpin_e2e_bench.exe", latency,
         {"backend": "PrintWindow", "strict": True, "latency_target_ms": latency_target_ms}),
        ("latency_legacy", "wpin_e2e_bench.exe", (*latency, "--low-latency-window"),
         {"backend": "PrintWindow-Legacy", "strict": True, "latency_target_ms": latency_target_ms}),
        ("self_test", "Wingpin.exe", ("--self-test", "{out}"), {"report_name": "result.json"}),
        ("single_window", "wpin_e2e_bench.exe", ("--out", "{out}"), {"report_name": "e2e_report.json"}),
        ("screen", "wpin_e2e_bench.exe", ("--screen", "--out", "{out}"), {"report_name": "screen_report.json"}),
    ]
    diagnostics = []
    if args.wgc_wait_ms is not None:
        report["wgc_wait_ms"] = args.wgc_wait_ms
        for mode in ("poll", "event"):
            diagnostics.append((f"latency_wgc_{mode}", "wpin_e2e_bench.exe", latency,
                                {"backend": "WGC", "wgc_wait": (mode, args.wgc_wait_ms)}))
    if expected_adapter:
        diagnostics.append(("h264_adapter_capability", "wpin_h264_adapter_probe.exe",
                            ("--expected-adapter", expected_adapter), {"timeout": 30}))
    if diagnostics:
        report["optional_diagnostic_cases"] = [name for name, *_ in diagnostics]

    for name, exe, options, settings in (*matrix, *diagnostics):
        if "backend" in settings:
            settings["report_name"] = "latency_report.json"
        cases[name] = run_case(bin_dir, out / name, exe, options, **settings)
        save()
        print(f"{name}: {cases[name]['status']}", flush=True)

    report["adapter_evidence"] = adapter_evidence(
        cases, expected_adapter, (name for name, _, _, settings in diagnostics if "wgc_wait" in settings))
    report["latency_target_met"] = all(cases[name]["status"] == "passed" for name in ("latency_default", "latency_legacy"))
    report["status"] = "completed"
    report["ok"] = (all(cases[name]["status"] == "passed" for name, *_ in matrix) and
                    (not expected_adapter or report["adapter_evidence"]["status"] == "matched"))
    save()
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
