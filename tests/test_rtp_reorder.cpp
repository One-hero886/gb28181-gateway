#include "rtp/port_pool.h"
#include "rtp/rtp_reorder.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <set>
#include <vector>

using gb28181::PortPool;
using gb28181::RtpPacketView;
using gb28181::RtpReorderBuffer;

namespace {

void FeedDummy(RtpReorderBuffer& rb, uint16_t seq, uint64_t now_ms) {
    static const uint8_t kByte = 0x42;
    RtpPacketView p{};
    p.seq = seq;
    p.payload = &kByte;
    p.payload_len = 1;
    rb.Push(p, now_ms);
}

} // namespace

int main() {
    // 1. Fixture B4: PortPool even-only allocation, exhaustion, release/reuse, and boundary edges
    {
        PortPool pool(10000, 10004);
        assert(pool.FreeCount() == 3);

        auto p1 = pool.AcquireEvenPort();
        auto p2 = pool.AcquireEvenPort();
        auto p3 = pool.AcquireEvenPort();
        assert(p1 && p2 && p3);
        assert((*p1 % 2 == 0) && (*p2 % 2 == 0) && (*p3 % 2 == 0));
        std::set<uint16_t> got{*p1, *p2, *p3};
        assert(got == (std::set<uint16_t>{10000, 10002, 10004}));
        assert(pool.FreeCount() == 0);
        assert(!pool.AcquireEvenPort().has_value());

        pool.Release(10001);
        pool.Release(9998);
        assert(pool.FreeCount() == 0);

        pool.Release(10002);
        pool.Release(10002);
        assert(pool.FreeCount() == 1);
        auto reused = pool.AcquireEvenPort();
        assert(reused && *reused == 10002);
        assert(pool.FreeCount() == 0);

        // Edge cases: 65535 overflow guard, port 0 exclusion, odd-only range, inverted range
        PortPool max_odd(65535, 65535);
        assert(max_odd.FreeCount() == 0 && !max_odd.AcquireEvenPort().has_value());

        PortPool zero_start(0, 4);
        assert(zero_start.FreeCount() == 2); // only 2 and 4, never 0
        auto z1 = zero_start.AcquireEvenPort();
        auto z2 = zero_start.AcquireEvenPort();
        assert(z1 && *z1 == 2 && z2 && *z2 == 4);

        PortPool single_odd(10001, 10001);
        assert(single_odd.FreeCount() == 0);

        PortPool inverted(20000, 10000);
        assert(inverted.FreeCount() == 0);

        // Cloud firewall default range 10000-20000
        PortPool cloud_pool(10000, 20000);
        assert(cloud_pool.FreeCount() == 5001);
        auto cp = cloud_pool.AcquireEvenPort();
        assert(cp && (*cp % 2 == 0) && *cp >= 10000 && *cp <= 20000);
    }

    // 2. Fixture B3a: Cross 65535 -> 0 wrap-around reorder + duplicate & stale filter
    {
        std::vector<uint16_t> out_seqs;
        RtpReorderBuffer rb([&](uint16_t seq, uint32_t, const uint8_t*, size_t) {
            out_seqs.push_back(seq);
        }, 64, 40);

        FeedDummy(rb, 65534, 0);
        FeedDummy(rb, 1,     5);
        FeedDummy(rb, 0,    10);
        FeedDummy(rb, 1,    12); // duplicate
        FeedDummy(rb, 65535,15); // fills gap -> drains 65535, 0, 1
        FeedDummy(rb, 2,    20);
        FeedDummy(rb, 65534,25); // stale

        const std::vector<uint16_t> expect = {65534, 65535, 0, 1, 2};
        assert(out_seqs == expect);
        assert(rb.stats().wrap_arounds == 1);
        assert(rb.stats().reordered_recovered == 2);
        assert(rb.stats().stale_or_duplicate == 2);
        assert(rb.stats().lost_packets == 0);
    }

    // 3. Fixture B3b: 40ms packet-loss timeout + multi-gap non-cascading timeout
    {
        std::vector<uint16_t> out_seqs;
        RtpReorderBuffer rb([&](uint16_t seq, uint32_t, const uint8_t*, size_t) {
            out_seqs.push_back(seq);
        }, 64, 40);

        FeedDummy(rb, 100, 0);
        FeedDummy(rb, 102, 10); // gap 101
        FeedDummy(rb, 104, 15); // second gap 103
        rb.CheckTimeout(49);    // waited 39ms < 40ms
        assert(out_seqs.size() == 1);
        rb.CheckTimeout(50);    // 50 - 10 == 40ms -> skip 101, emit 102
        assert(out_seqs == (std::vector<uint16_t>{100, 102}));
        rb.CheckTimeout(55);    // 55 - 15 == 40ms -> skip 103, emit 104 (no cascading delay!)
        assert(out_seqs == (std::vector<uint16_t>{100, 102, 104}));
        assert(rb.stats().lost_packets == 2);
    }

    // 4. Fixture B3c: Window overflow (diff >= 64) + fresh arrival_ms preserved
    {
        std::vector<uint16_t> out_seqs;
        RtpReorderBuffer rb([&](uint16_t seq, uint32_t, const uint8_t*, size_t) {
            out_seqs.push_back(seq);
        }, 64, 40);

        FeedDummy(rb, 100, 0);
        FeedDummy(rb, 102, 1);
        FeedDummy(rb, 160, 35);
        FeedDummy(rb, 166, 38); // diff=65 >= 64 -> skips 101, drains 102, keeps 160@35 & 166@38
        rb.CheckTimeout(41);    // 41 - 35 = 6ms < 40ms -> must NOT prematurely drop 103..159!
        assert(out_seqs == (std::vector<uint16_t>{100, 102}));
        rb.Flush();
        assert(out_seqs == (std::vector<uint16_t>{100, 102, 160, 166}));
        assert(rb.stats().lost_packets == 63); // 101 + 103..159 (57) + 161..165 (5) = 63
    }

    // 5. Non-power-of-2 & oversized window_size normalization (no wrap collision or int16 overflow)
    {
        std::vector<uint16_t> out_seqs;
        RtpReorderBuffer rb([&](uint16_t seq, uint32_t, const uint8_t*, size_t) {
            out_seqs.push_back(seq);
        }, 100, 40); // rounds up to 128 (divides 65536)
        assert(rb.window_size() == 128);

        FeedDummy(rb, 65499, 0);
        FeedDummy(rb, 65535, 1);
        FeedDummy(rb, 35,    2);
        rb.Flush();
        assert(out_seqs == (std::vector<uint16_t>{65499, 65535, 35}));

        std::vector<uint16_t> out2;
        RtpReorderBuffer rb_big([&](uint16_t seq, uint32_t, const uint8_t*, size_t) {
            out2.push_back(seq);
        }, 32768, 40); // clamps to 16384 (< 32768)
        assert(rb_big.window_size() == 16384);
        FeedDummy(rb_big, 100, 0);
        FeedDummy(rb_big, 102, 1);
        rb_big.Flush();
        assert(out2 == (std::vector<uint16_t>{100, 102}));
    }

    std::cout << "test_rtp_reorder PASSED\n";
    return 0;
}
