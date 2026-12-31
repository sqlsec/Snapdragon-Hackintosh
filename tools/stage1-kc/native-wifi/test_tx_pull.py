#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the driver's actual pull functions with a host queue and exercise the XNU advisory."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
kc = root / "tools/stage1-kc"
wifi = (kc / "native-wifi/X1EWifi.cpp").read_text()
net = (kc / "native-display/X1EEthernet.cpp").read_text()
patch = (root / "patches/xnu-x1e/0053-x1e-wifi-tcp-advisory.patch").read_text()
added = "\n".join(line[1:] for line in patch.splitlines() if line.startswith("+") and not line.startswith("+++"))
assert added.count("x1e_wifi_notify(fqs->") == 2
assert added.count("ret == CLASSQEQ_SUCCESS && pkt->pktsched_ptype == QP_MBUF") == 2
assert added.count("tfc_type == FQ_TFC_C") == 2


def section(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]


source = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
struct Device { unsigned family, subfamily; const char *prefix; };
using ifnet_t = Device *;
constexpr unsigned IPPROTO_TCP=6, FLOWSRC_INPCB=1, PKTF_FLOW_ADV=1, PKTF_FLOW_LOCALSRC=2;
constexpr unsigned IFNET_FAMILY_ETHERNET=2, IFNET_SUBFAMILY_WIFI=3;
unsigned ifnet_family(ifnet_t i) { return i->family; }
unsigned ifnet_subfamily(ifnet_t i) { return i->subfamily; }
const char *ifnet_name(ifnet_t i) { return i->prefix; }
""" + section(added, "static inline bool", "/* Only successfully") + section(
    wifi, "static uint32_t txOutstanding", "void ethMbufRelease"
) + r"""
using IOReturn = int;
using IOOptionBits = unsigned;
enum { kIOReturnSuccess, kIOReturnNoResources, kIOReturnNoFrames };
struct Frame { Frame *next; unsigned serial; };
using mbuf_t = Frame *;
mbuf_t mbuf_nextpkt(mbuf_t m) { return m->next; }
void mbuf_setnextpkt(mbuf_t m, mbuf_t n) { m->next = n; }
struct IONetworkInterface {
    unsigned seq = 0, remaining = 0;
    IOReturn dequeueOutputPackets(uint32_t n, mbuf_t *head, mbuf_t *tail, uint32_t *count) {
        assert(n > 0 && n <= 32);
        if (!remaining) return kIOReturnNoFrames;
        *count = std::min(n, remaining);
        remaining -= *count;
        for (unsigned i = 0; i < *count; i++) {
            auto f = new Frame{nullptr, seq++};
            if (i) (*tail)->next = f;
            else *head = f;
            *tail = f;
        }
        return kIOReturnSuccess;
    }
};
static auto gWifiTxRoom = ethRoom;
static bool gWifiLink = true, gWifiOutput = true;
struct X1EEthernet {
    bool fIsAwdl = false, fPull = true;
    unsigned seq = 0;
    IOReturn outputStart(IONetworkInterface *, IOOptionBits);
    void outputPacket(mbuf_t p, void *) {
        assert(p && !p->next && p->serial == seq++);
        ethAccount();
        delete p;
    }
};
""" + section(net, "IOReturn X1EEthernet::outputStart", "void X1EEthernet::wifiOutputReady") + r"""
int main() {
    Device sta{2,3,"en"}, wired{2,0,"en"}, awdl{2,3,"awdl"}, other{0,3,"en"};
    constexpr unsigned step = 256 * 1024;
    for (auto *dev : {&sta, &wired, &awdl, &other, static_cast<Device *>(nullptr)})
        for (unsigned proto : {6u,17u})
            for (unsigned src : {1u,2u})
                for (unsigned flags = 0; flags < 8; ++flags)
                    for (unsigned before : {0u,step-1,step,2*step-2,UINT32_MAX})
                        for (unsigned len : {0u,1u,2u,step}) {
                            bool boundary = (uint64_t(before)+len)/step != before/step;
                            bool expected = dev == &sta && proto == 6 && src == 1 && (flags & 3) == 3 && boundary;
                            assert(x1e_wifi_notify(dev,before,len,proto,src,flags) == expected);
                        }
    puts("PASS interface selection and TCP threshold crossings");
    for (unsigned limit : {8u,16u,127u,128u}) {
        txLimit = limit;
        txPeak = txOutstanding = txWaiting = txPauses = txResumes = 0;
        X1EEthernet eth;
        IONetworkInterface dev;
        dev.remaining = 100000;
        gWifiLink = false;
        assert(eth.outputStart(&dev,0) == kIOReturnNoResources && dev.remaining == 100000);
        gWifiLink = true;
        eth.fIsAwdl = true;
        assert(eth.outputStart(&dev,0) == kIOReturnNoResources && dev.remaining == 100000);
        eth.fIsAwdl = false;
        while (dev.remaining) {
            auto rc = eth.outputStart(&dev,0);
            assert(txOutstanding <= limit);
            if (rc == kIOReturnNoResources) {
                assert(txOutstanding == limit);
                while (txOutstanding > limit/2+1) {
                    ethComplete();
                    assert(!ethShouldResume());
                }
                ethComplete();
                assert(ethShouldResume() && !ethShouldResume());
                ++txResumes;
            } else assert(rc == kIOReturnSuccess);
        }
        assert(txPauses > 0 && txPauses == txResumes);
        while (txOutstanding) ethComplete();
        assert(dev.seq == 100000 && eth.seq == 100000 && txPeak == limit);
        assert(eth.outputStart(&dev,0) == kIOReturnNoFrames);
    }
    for (unsigned i = 0; i < 500; ++i) {
        txWaiting = 0;
        txOutstanding = txLimit;
        bool signal = false;
        std::thread t([&]{
            for (unsigned j = 0; j < txLimit; ++j) ethComplete();
            signal = ethShouldResume();
        });
        unsigned room = ethRoom();
        t.join();
        assert((room || signal) && !txOutstanding);
    }
    puts("PASS 400000 ordered packets, link down, AWDL, low watermark and 500 drain/arm races");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "tx.cpp"
    path.write_text(source)
    exe = path.with_suffix(".exe" if os.name == "nt" else "")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-pthread", "-O1", "-Wall",
                    "-Wextra", "-Werror", "-fno-omit-frame-pointer", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", str(path), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=60)
