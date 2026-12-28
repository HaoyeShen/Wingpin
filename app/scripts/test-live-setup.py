"""Check the real serialized LiveController setup locally, without screen or mic.

Requires websockets 15+. Run after cpp/build.sh using an isolated test build.
"""
import argparse
import json
from pathlib import Path
from queue import Queue
import subprocess
import tempfile
from threading import Thread
from websockets.sync.server import serve

def replay(sock):
    message = json.loads(sock.recv(timeout=4))
    sock.send(json.dumps({"setupComplete": {}} if "setup" in message else {"type": "session.updated"}))
    # The peer is intentionally finished. Drain the socket and make a close
    # failure or an unexpected media packet fail the parent test as well.
    sock.close(code=1000)
    extras=list(sock)
    messages.put((message, len(extras), sock.close_code))

def read_system(msg, vendor, spoken):
    if vendor.startswith("gemini"):
        setup = msg["setup"]
        assert setup["model"] == "models/test"
        assert setup["generationConfig"]["responseModalities"] == ["AUDIO" if spoken else "TEXT"]
        assert "tools" not in setup
        return setup["systemInstruction"]["parts"][0]["text"]
    assert msg["type"] == "session.update"
    cfg = msg["session"]
    assert "tools" not in cfg
    if vendor.startswith("qwen"):
        assert cfg["modalities"] == (["text", "audio"] if spoken else ["text"])
    else:
        assert cfg["type"] == "realtime"
        assert cfg["output_modalities"] == ["audio" if spoken else "text"]
    return cfg["instructions"]

def build(root, destination):
    subprocess.run(["/usr/bin/clang++","-std=c++20","-O2","-Wall","-Wextra","-Werror",
                    "-mmacosx-version-min=14.0","-Iinclude","-isystem","vendor",
                    "tests/test_live_setup.cpp","build/ecu_live.o","build/ecu_json.o",
                    "build/ecu_fast.o","-framework","Foundation","-framework","CoreFoundation",
                    "-framework","CoreGraphics","-framework","ImageIO","-o",str(destination)],
                   check=True,cwd=root)

if __name__ == "__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("--cpp",type=Path,default=Path(__file__).resolve().parents[2]/"cpp")
    args=parser.parse_args()
    messages = Queue()
    passed = []
    with tempfile.TemporaryDirectory(prefix="wpin-protocol-") as tmp:
        dest=Path(tmp)/"test-live"
        build(args.cpp.resolve(),dest)
        with serve(replay, "127.0.0.1", 0, compression=None,close_timeout=1) as ws:
            thread=Thread(target=ws.serve_forever,daemon=True)
            thread.start()
            try:
                url="ws://127.0.0.1:"+str(ws.socket.getsockname()[1])
                for name in ("gemini-live","gemini-duplex","openai-realtime","qwen-realtime"):
                    for modality in ("text","audio"):
                        subprocess.run([str(dest),url,name,modality],check=True,timeout=8,
                                       env={"PATH":"/usr/bin:/bin","HOME":tmp,"CFFIXED_USER_HOME":tmp})
                        msg,extras,code=messages.get(timeout=2)
                        assert extras==0 and code==1000, (name,modality,extras,code)
                        sys_text=read_system(msg,name,modality=="audio")
                        ok=all(key in sys_text for key in ("macOS", "⌘A","⌘F","⌘Z","⌘⇧Z","⇧Tab",
                            "Do not claim to perform desktop actions","focus","passwords"))
                        passed.append(ok)
                        print(f"{name} {modality} request_ok=1 close={code} extra={extras} guidance={int(ok)}")
            finally:
                ws.shutdown()
                thread.join(timeout=2)
        assert messages.empty()
    print(f"validated {sum(passed)}/{len(passed)}")
    assert len(passed)==8 and all(passed)
