#include "../src/win_live_queue.hpp"

#include <cstdlib>
#include <iostream>

using ecu::live::media::Frame;
using ecu::live::media::Queue;

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

Frame audio(uint64_t now, uint64_t seq, size_t size = 2) {
    return {true, now, seq, false, std::vector<uint8_t>(size)};
}

Frame image(uint64_t now, uint64_t seq, bool changed = false) {
    return {false, now, seq, changed, {1}};
}

void expect(Queue& queue, uint64_t now, bool is_audio, uint64_t seq) {
    const auto frame = queue.take(now);
    require(frame && frame->audio == is_audio && frame->seq == seq, "unexpected frame or scheduling order");
}
} // namespace

int main() {
    using ecu::live::media::configured_image_interval;
    require(configured_image_interval("", 1000) == 1000, "missing config should use service floor");
    require(configured_image_interval("500", 2000) == 2000, "config must not bypass service floor");
    require(configured_image_interval("2500", 1000) == 2500, "valid config ignored");
    require(configured_image_interval("2000junk", 1000) == 1000, "invalid config accepted");
    require(configured_image_interval("-500", 2000) == 2000, "negative config accepted");
    Queue queue;
    queue.configure(1000, false);
    for (uint64_t i = 1; i <= Queue::audio_limit; ++i)
        require(queue.push(audio(0, i)), "audio FIFO rejected before capacity");
    require(!queue.push(audio(0, 65)), "audio FIFO must reject overflow");
    require(queue.push(image(0, 100)), "audio FIFO must not block image");
    require(queue.push(image(0, 101, true)), "new image should replace old image");
    require(!queue.push(image(0, 100)), "older image must not replace newest");
    expect(queue, 0, true, 1);
    expect(queue, 0, false, 101);
    for (uint64_t i = 2; i <= Queue::audio_limit; ++i) expect(queue, 0, true, i);
    require(!queue.take(0), "image slot should only contain latest frame");

    // Even significant images cannot bypass the minimum interval.
    require(queue.push(image(800, 102, true)), "changed image rejected");
    require(queue.push(image(900, 103)), "latest static image rejected");
    require(!queue.take(999), "changed image bypassed rate limit");
    expect(queue, 1000, false, 103);
    require(queue.push(image(4500, 104)), "static image rejected");
    require(!queue.take(5999), "unchanged image must use slower cadence");
    expect(queue, 6000, false, 104);

    require(queue.push(image(6100, 105)), "pre-action image rejected");
    queue.request_fresh_image();
    require(!queue.take(7000), "pre-action pending frame must be discarded");
    require(!queue.push(image(7000, 105)), "pre-action sequence must not return");
    require(queue.push(image(7000, 106)), "post-action frame rejected");
    expect(queue, 7000, false, 106);
    queue.request_fresh_image();
    require(queue.push(image(7001, 107)), "post-action frame rejected");
    require(!queue.take(7999), "action must not bypass interval");
    expect(queue, 8000, false, 107);

    require(queue.push(audio(8100, 1)), "audio rejected");
    require(queue.push(image(8100, 108, true)), "image rejected");
    queue.clear();
    require(!queue.take(8200), "privacy discard must empty both queues");
    require(queue.push(image(8200, 1)), "new privacy generation image rejected");
    require(!queue.take(8999), "privacy discard must preserve rate limit");
    expect(queue, 9000, false, 1);

    queue.configure(2000, true);
    require(queue.push(image(0, 1, true)), "Qwen image rejected");
    require(!queue.take(0), "Qwen image sent before audio");
    require(queue.push(audio(0, 1)), "Qwen audio rejected");
    expect(queue, 0, true, 1);
    expect(queue, 0, false, 1);
    queue.note_image_sent(100);
    require(queue.push(image(1000, 2, true)), "Qwen second image rejected");
    require(!queue.take(2100), "Qwen must receive fresh audio before next image");
    require(queue.push(audio(2100, 2)), "Qwen second audio rejected");
    expect(queue, 2100, true, 2);
    expect(queue, 2100, false, 2);
    queue.note_image_sent(2200);
    require(queue.push(audio(4000, 3)), "Qwen third audio rejected");
    require(queue.push(image(4000, 3, true)), "Qwen third image rejected");
    expect(queue, 4000, true, 3);
    require(!queue.take(4199), "outbound encoding delay must not shrink interval");
    expect(queue, 4200, false, 3);

    queue.configure(3000, false);
    require(queue.push(audio(0, 1, Queue::audio_byte_limit)), "audio byte capacity rejected");
    require(!queue.push(audio(1, 2)), "audio byte capacity exceeded");
    require(queue.push(audio(500, 3)), "expired audio did not free capacity");
    expect(queue, 500, true, 3);
    require(queue.push(image(500, 10)), "image rejected");
    expect(queue, 500, false, 10);
    require(queue.push(image(1000, 11, true)), "image rejected");
    require(!queue.take(3499), "configured interval ignored");
    expect(queue, 3500, false, 11);
    require(queue.push(image(3600, 12)), "image rejected");
    require(!queue.take(8600), "expired image was sent");
    require(queue.push(image(8800, 13)), "static image rejected");
    require(!queue.take(9499), "slow configured cadence must still reduce static image frequency");
    expect(queue, 9500, false, 13);
    // Verify next_image_wait_ms and take_pending/note_image_sent commit semantics.
    queue.configure(500, false);
    require(!queue.next_image_wait_ms(0).has_value(), "empty queue must not have image wait");
    require(queue.push(image(0, 1)), "initial image rejected");
    require(queue.next_image_wait_ms(0) == 0, "initial image should be due immediately");
    auto pending = queue.take_pending(0);
    require(pending && pending->seq == 1, "take_pending failed");
    // Simulate frame_current() rejecting the taken frame before transmit.
    // Rate-limit window must NOT be consumed, and refresh need stays pending.
    require(queue.push(image(10, 2)), "replacement image after drop rejected");
    require(queue.next_image_wait_ms(10) == 0, "dropped frame must not consume quota");
    auto sent = queue.take_pending(10);
    require(sent && sent->seq == 2, "replacement take_pending failed");
    queue.note_image_sent(15, true);
    require(queue.push(image(100, 3, true)), "changed image rejected");
    require(queue.next_image_wait_ms(100) == 415, "exact wait ms mismatch");
    require(!queue.take_pending(514), "changed image bypassed commit interval");
    require(queue.next_image_wait_ms(514) == 1, "remaining wait ms should be 1");
    require(queue.next_image_wait_ms(515) == 0, "wait ms should reach 0 at boundary");
    auto after_wait = queue.take_pending(515);
    require(after_wait && after_wait->seq == 3, "image should send at boundary");
    queue.note_image_sent(515, true);
    // Non-significant frame must wait for static_interval_ (5000 ms).
    require(queue.push(image(900, 4, false)), "static image rejected");
    require(queue.next_image_wait_ms(1015) == 4500, "static wait ms mismatch");
    require(!queue.take_pending(5514), "static image bypassed static cadence");
    require(queue.take_pending(5515).has_value(), "static image should send at 5000ms");
    std::cout << "live media queue tests passed\n";
}
