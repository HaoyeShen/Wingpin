// Only used by test-live-setup.py, with a disposable loopback WebSocket.
// No capture, keyboard, microphone or real provider credentials are used.
#include "ecu_live.hpp"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <cstdlib>
using namespace std::chrono_literals;

int main(int argc,char** argv) {
    if (argc != 4) return 2;
    const std::string url = argv[1];
    const auto local = std::string("ws://127.0.0.1:");
    if (!url.starts_with(local) || url.size() <= local.size() ||
        url.find_first_not_of("0123456789",local.size()) != std::string::npos) return 2;
    const auto port = std::strtol(url.c_str()+local.size(), nullptr, 10);
    if (port < 1024 || port > 65535) return 2;
    for (const auto* prefix: {"DASHSCOPE","OPENAI","GEMINI"}) {
        if (setenv((std::string(prefix)+"_BASE_URL").c_str(),url.c_str(),1) ||
            setenv((std::string(prefix)+"_API_KEY").c_str(),"loopback-only",1)) return 2;
    }
    const auto provider = std::string(argv[2]);
    if (provider != "gemini-live" && provider != "gemini-duplex" &&
        provider != "openai-realtime" && provider != "qwen-realtime") return 2;
    std::mutex mutex;
    std::condition_variable condition;
    bool ready=false, ended=false;
    ecu::live::LiveCallbacks cb;
    cb.privacy_held=[] { return false; };
    cb.emit=[&](const std::string& event, const ecu::json::Value& data) {
        if (event != "live.state") return;
        std::lock_guard lock(mutex);
        if (data.get("on") && data.get("on")->as_bool()) ready=true;
        else ended=true;
        condition.notify_all();
    };
    ecu::live::LiveController instance(std::move(cb));
    instance.start(provider + ":test",std::string(argv[3])=="audio");
    bool ok=false;
    {
        std::unique_lock lock(mutex);
        // The test peer acknowledges setup and ends its one-message session.
        // Keep Foundation alive until it has processed the close as well.
        ok=condition.wait_for(lock,5s,[&]{ return ended; }) && ready;
    }
    instance.stop(false);
    return ok ? 0 : 3;
}
