// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for the X1ESensors.h QMI_SNS_CLIENT ALS event decoder.
#include "X1ESensors.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace {

struct Sample {
    uint32_t luxCentis;
    uint16_t cctK;
    uint16_t cx10k;
    uint16_t cy10k;
    unsigned calls;
};

void on_sample(void *ctx, uint32_t luxCentis, uint16_t cctK, uint16_t cx10k, uint16_t cy10k)
{
    auto *s = static_cast<Sample *>(ctx);
    s->luxCentis = luxCentis;
    s->cctK = cctK;
    s->cx10k = cx10k;
    s->cy10k = cy10k;
    s->calls++;
}

uint32_t f32bits(float v)
{
    uint32_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    return bits;
}

size_t appendEvent(uint8_t *out, size_t cap, size_t pos, const uint8_t *payload, size_t len)
{
    uint8_t ev[256];
    size_t ep = x1e_sns::pbPutFixed32(ev, 0, sizeof(ev), 1u, x1e_sns::kMsgSensorEvent);
    assert(ep != 0);
    ep = x1e_sns::pbPutBytes(ev, static_cast<uint32_t>(ep), sizeof(ev), 3u, payload, static_cast<uint32_t>(len));
    assert(ep != 0);
    return x1e_sns::pbPutBytes(out, static_cast<uint32_t>(pos), static_cast<uint32_t>(cap), 2u, ev, static_cast<uint32_t>(ep));
}

size_t buildIndication(uint8_t *out, size_t cap, const float values[4])
{
    uint8_t sensor[128];
    size_t sp = 0;
    for (unsigned i = 0; i < 4; ++i) {
        sp = x1e_sns::pbPutFixed32(sensor, static_cast<uint32_t>(sp), sizeof(sensor), 1u, f32bits(values[i]));
        assert(sp != 0);
    }

    uint8_t pb[256];
    size_t pbLen = appendEvent(pb, sizeof(pb), 0, sensor, sp);
    assert(pbLen != 0 && pbLen <= 65535);

    uint8_t tlvValue[512];
    tlvValue[0] = static_cast<uint8_t>(pbLen & 0xFFu);
    tlvValue[1] = static_cast<uint8_t>((pbLen >> 8) & 0xFFu);
    memcpy(tlvValue + 2, pb, pbLen);
    const size_t valueLen = 2 + pbLen;
    const size_t msgLen = 3 + valueLen;
    assert(7 + msgLen <= cap);

    out[0] = QCOM_QMI_INDICATION;
    out[1] = 0x34u;
    out[2] = 0x12u;
    out[3] = static_cast<uint8_t>(x1e_sns::kQmiReportInd1 & 0xFFu);
    out[4] = static_cast<uint8_t>(x1e_sns::kQmiReportInd1 >> 8);
    out[5] = static_cast<uint8_t>(msgLen & 0xFFu);
    out[6] = static_cast<uint8_t>(msgLen >> 8);
    out[7] = 0x02u;
    out[8] = static_cast<uint8_t>(valueLen & 0xFFu);
    out[9] = static_cast<uint8_t>(valueLen >> 8);
    memcpy(out + 10, tlvValue, valueLen);
    return 7 + msgLen;
}

void testScaledConversions()
{
    assert(x1e_sns::f32BitsToCentis(f32bits(123.5f)) == 12350u);
    assert(x1e_sns::f32BitsToScaled(f32bits(0.3127f), 10000ULL, 10000u) == 3127u);
    assert(x1e_sns::f32BitsToCentis(f32bits(-1.0f)) == 0u);
    assert(x1e_sns::f32BitsToCentis(0u) == 0u);
}

void testAmbientLightIndication()
{
    x1e_sns::State st{};
    Sample sample{};
    st.onAlsSample = on_sample;
    st.alsCtx = &sample;

    const float values[4] = { 123.5f, 6500.0f, 0.3125f, 0.328125f };
    uint8_t qmi[512];
    const size_t len = buildIndication(qmi, sizeof(qmi), values);
    x1e_sns::onQrtrData(nullptr, &st, x1e_sns::kLocalPort, qmi, static_cast<uint32_t>(len));

    assert(st.indRx == 1u && st.alsEvents == 1u && st.lastNData == 4u);
    assert(sample.calls == 1u);
    assert(sample.luxCentis == 12350u && sample.cctK == 6500u);
    assert(sample.cx10k == 3125u && sample.cy10k == 3281u);
    assert(st.lastLuxMilli == 123500);

    char status[512];
    const size_t n = x1e_sns::formatStatus(&st, status, sizeof(status));
    assert(n > 0u && strstr(status, "alsEv=1") != nullptr && strstr(status, "n=4") != nullptr);
}

void testMalformedAndWrongPort()
{
    x1e_sns::State st{};
    Sample sample{};
    st.onAlsSample = on_sample;
    st.alsCtx = &sample;

    uint8_t bad[10] = { QCOM_QMI_INDICATION, 0, 0, 0x21, 0, 0xFF, 0x7F, 0x02, 0xFF, 0xFF };
    x1e_sns::onQrtrData(nullptr, &st, x1e_sns::kLocalPort, bad, sizeof(bad));
    x1e_sns::onQrtrData(nullptr, &st, x1e_sns::kLocalPort, nullptr, 0);
    assert(st.alsEvents == 0u && sample.calls == 0u);

    const float values[4] = { 1.0f, 5000.0f, 0.31f, 0.33f };
    uint8_t qmi[512];
    const size_t len = buildIndication(qmi, sizeof(qmi), values);
    x1e_sns::onQrtrData(nullptr, &st, x1e_sns::kLocalPort + 1u, qmi, static_cast<uint32_t>(len));
    assert(st.alsEvents == 0u && sample.calls == 0u);
}

} // namespace

int main()
{
    testScaledConversions();
    testAmbientLightIndication();
    testMalformedAndWrongPort();
    printf("PASS: test_sensors_als (QMI SNS indication + fixed-point decode)\n");
    return 0;
}
