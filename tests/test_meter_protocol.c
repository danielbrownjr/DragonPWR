// SPDX-License-Identifier: MIT
#include "dp_meter_protocol.h"
#include <assert.h>
#include <math.h>
typedef struct { unsigned calls, fail_at; bool change; } fake_t;
static bool fake_read(void *ctx, uint8_t reg, size_t width, uint32_t *value)
{
    fake_t *f = ctx;
    const uint8_t order[] = {0x00,0x01,0x13,0x02,0x72,0x70,0x73,0x26,0x24,0x2c,0x23,0x00,0x01,0x02,0x13};
    uint8_t req[2];
    assert(f->calls < 15 && reg == order[f->calls]);
    assert(dp_meter_request(reg, width, req));
    if (++f->calls == f->fail_at) return false;
    *value = (reg == 0 && f->change && f->calls > 11) ? 1u : reg;
    return true;
}
typedef struct {
    unsigned step;
    bool flush_fail, send_fail, extra, guard_error;
    int reply_count;
    uint8_t checksum;
} mock_io_t;

static bool mock_flush(void *ctx)
{
    mock_io_t *m = ctx;
    assert(m->step++ == 0);
    return !m->flush_fail;
}
static bool mock_send(void *ctx, const uint8_t *bytes, size_t count)
{
    mock_io_t *m = ctx;
    assert(m->step++ == 1 && count == 2);
    assert(bytes[0] == 0xa5 && bytes[1] == 0x26);
    return !m->send_fail;
}
static int mock_receive(void *ctx, uint8_t *bytes, size_t count, unsigned ms)
{
    mock_io_t *m = ctx;
    if (m->step++ == 2) {
        assert(count == 4 && ms == 80);
        bytes[0] = 1; bytes[1] = 2; bytes[2] = 3; bytes[3] = m->checksum;
        return m->reply_count;
    }
    assert(m->step == 4 && count == 1 && ms == 5);
    if (m->extra) bytes[0] = 0xff;
    return m->guard_error ? -1 : m->extra ? 1 : 0;
}
static bool stock_read(void *ctx, uint8_t reg, size_t width, uint32_t *value)
{
    fake_t *f = ctx;
    const uint8_t order[] = {0x26,0x24,0x2c,0x25,0x23,0x00};
    const size_t widths[] = {3,3,4,3,2,2};
    assert(f->calls < DP_METER_STOCK_BURST_COUNT);
    assert(reg == order[f->calls] && width == widths[f->calls]);
    uint8_t req[2];
    assert(dp_meter_request(reg, width, req));
    *value = reg;
    return ++f->calls != f->fail_at;
}
static bool stock_send(void *ctx, const uint8_t *bytes, size_t count)
{
    mock_io_t *m = ctx;
    assert(m->step++ == 0 && count == 2 && bytes[0] == 0xa5 && bytes[1] == 0x26);
    return !m->send_fail;
}
static int stock_receive(void *ctx, uint8_t *bytes, size_t count, unsigned ms)
{
    mock_io_t *m = ctx;
    assert(m->step++ == 1 && count == 4 && ms == 30);
    bytes[0]=1; bytes[1]=2; bytes[2]=3; bytes[3]=m->checksum;
    return m->reply_count;
}
/* A late position-2 response remains in RX through the idle interval.
 * Without recovery the following position-1 checksum deterministically fails. */
typedef struct { uint8_t ring[320]; size_t count; bool error; unsigned sends; } late_io_t;
static bool late_send(void *ctx, const uint8_t *bytes, size_t count)
{
    late_io_t *m=ctx;
    assert(count==2 && m->count+3<=sizeof(m->ring));
    ++m->sends;
    m->ring[m->count++]=0x0a;
    m->ring[m->count++]=0x04;
    m->ring[m->count++]=(uint8_t)~(bytes[0]+bytes[1]+0x0a+0x04);
    return true;
}
static int late_receive(void *ctx, uint8_t *bytes, size_t count, unsigned ms)
{
    late_io_t *m=ctx;
    assert(ms==0 || ms==30);
    if(m->error)return -1;
    size_t n=m->count<count?m->count:count;
    for(size_t i=0;i<n;++i)bytes[i]=m->ring[i];
    for(size_t i=n;i<m->count;++i)m->ring[i-n]=m->ring[i];
    m->count-=n;
    return (int)n;
}
static void test_resync(void)
{
    late_io_t m={0};
    const dp_meter_io_t io={.ctx=&m,.send=late_send,.receive=late_receive};
    const uint8_t prior[]={0xa5,0x01};
    dp_meter_tx_diag_t d;
    uint32_t value=0,discarded=0;
    assert(late_send(&m,prior,2)); /* delayed response already buffered */
    assert(!dp_meter_stock_transaction(&io,0x00,2,&value,&d));
    assert(d.result==DP_METER_TX_CHECKSUM && m.count==3);
    assert(dp_meter_resync_drain(&io,&discarded));
    assert(discarded==3 && m.count==0 && m.sends==2);
    assert(dp_meter_stock_transaction(&io,0x00,2,&value,&d));
    assert(value==0x0a04 && m.count==0 && m.sends==3);
    assert(dp_meter_resync_drain(&io,&discarded) && discarded==0);
    m.count=sizeof(m.ring);
    assert(!dp_meter_resync_drain(&io,&discarded) && discarded==256 && m.count==64);
    assert(dp_meter_resync_drain(&io,&discarded) && discarded==64 && m.count==0);
    m.error=true;
    assert(!dp_meter_resync_drain(&io,&discarded) && discarded==0);
    assert(m.sends==3);
}

int main(void)
{
    test_resync();
    uint8_t req[2];
    uint32_t value = 123;
    assert(dp_meter_request(0x26, 3, req));
    assert(req[0] == 0xa5 && req[1] == 0x26);
    const uint8_t good[] = {0x01, 0x02, 0x03, 0x2e};
    assert(dp_meter_decode(0x26, 3, good, sizeof(good), &value));
    assert(value == 0x010203);
    assert(!dp_meter_decode(0x26, 3, good, 3, &value));
    assert(!dp_meter_decode(0x24, 3, good, 4, &value));
    assert(value == 0x010203);
    assert(!dp_meter_request(0xea, 2, req));
    assert(!dp_meter_request(0x42, 2, req));
    assert(!dp_meter_request(0x28, 3, req));
    assert(!dp_meter_request(0x26, 4, req));
    assert(!dp_meter_request(0xa6, 3, req));
    assert(!dp_meter_request(0x26, 0, req));
    assert(!dp_meter_decode(0x26, 3, NULL, 4, &value));
    const uint8_t corrupt[] = {1, 2, 3, 0x2f};
    assert(!dp_meter_decode(0x26, 3, corrupt, 4, &value));
    assert(value == 0x010203);
    // Synthetic register vectors using the recovered BTT equations.
    dp_meter_snapshot_t s = {
        .status = DP_METER_FRESH, .syscon = 0x0a04, .emucon = 0x0181,
        .emucon2 = 0x046d, .voltage_raw = 4194304, .voltage_coef = 6120,
        .current_raw = 4194304, .current_coef = 2000,
        .power_raw = 0x40000000, .power_coef = 102,
        .frequency_raw = 7457
    };
    dp_meter_values_t v = dp_meter_values(&s);
    assert(!v.voltage_reason && fabsf(v.voltage - 120) < 0.001f);
    assert(!v.current_reason && fabsf(v.current - 1) < 0.001f);
    assert(!v.power_reason && fabsf(v.power - 100) < 0.001f);
    assert(!v.frequency_reason && fabsf(v.frequency - 60) < 0.01f);
    s.power_raw = 0xc0000000;
    v = dp_meter_values(&s);
    assert(!v.power_reason && fabsf(v.power + 100) < 0.001f);
    s.current_raw = 0x800000;
    v = dp_meter_values(&s);
    assert(!v.current_reason && v.current == 0 && v.power == 0);
    s.current_raw = 4194304;
    s.syscon ^= 1u << 9;
    v = dp_meter_values(&s);
    assert(v.current_reason && v.power_reason && !v.voltage_reason);
    for (uint32_t gain = 4; gain <= 7; ++gain) {
        s.syscon = 0x0a00u | gain;
        v = dp_meter_values(&s);
        assert(!v.current_reason && !v.power_reason);
    }
    s.syscon = 0x0a03;
    assert(dp_meter_values(&s).current_reason);
    s.syscon = 0x0a04;
    s.power_coef = 0;
    assert(dp_meter_values(&s).power_reason);
    s.power_coef = 102;
    s.emucon = 0;
    assert(dp_meter_values(&s).power_reason);
    s.emucon = 0x0181;
    s.emucon = 0;
    s.emucon2 = 1;
    v = dp_meter_values(&s);
    assert(!v.voltage_reason && !v.current_reason && v.power_reason && v.frequency_reason);
    assert(fabsf(v.voltage - 120) < 0.001f && fabsf(v.current - 1) < 0.001f);
    s.emucon = 0x0181;
    v = dp_meter_values(&s);
    assert(!v.voltage_reason && !v.current_reason && v.power_reason && v.frequency_reason);
    s.emucon2 = 0;
    v = dp_meter_values(&s);
    assert(v.frequency_reason && v.voltage_reason && v.current_reason && v.power_reason);
    s.emucon2 = 0x046d;
    s.frequency_raw = 0;
    assert(dp_meter_values(&s).frequency_reason);
    s.frequency_raw = 7457;
    s.voltage_coef = 0xffff;
    assert(dp_meter_values(&s).voltage_reason);
    s.voltage_coef = 6120;
    s.current_coef = 0xffff;
    assert(dp_meter_values(&s).current_reason);
    s.current_coef = 2000;
    s.power_coef = 0xffff;
    assert(dp_meter_values(&s).power_reason);
    s.power_coef = 102;
    s.emucon = 0x0181 | (1u << 9);
    assert(dp_meter_values(&s).voltage_reason);
    s.emucon = 0x0181 | (1u << 4);
    assert(dp_meter_values(&s).voltage_reason);
    s.emucon = 0x0181 | (1u << 5);
    assert(dp_meter_values(&s).current_reason);
    s.emucon = 0x0181;
    s.status = DP_METER_INVALID;
    assert(dp_meter_values(&s).voltage_reason);
    s.status = DP_METER_FRESH;
    assert(!dp_meter_values(&s).voltage_reason);
    assert(dp_meter_freshness(DP_METER_FRESH, 100, 3000100) == DP_METER_FRESH);
    assert(dp_meter_freshness(DP_METER_FRESH, 100, 3000101) == DP_METER_STALE);
    assert(dp_meter_freshness(DP_METER_INVALID, 100, 3000101) == DP_METER_INVALID);
    assert(dp_meter_freshness(DP_METER_UNAVAILABLE, 0, 3000101) == DP_METER_UNAVAILABLE);
    s.status = DP_METER_STALE;
    assert(dp_meter_values(&s).power_reason);
    mock_io_t mock = {.reply_count=4, .checksum=0x2e};
    const dp_meter_io_t io = {.ctx=&mock, .flush=mock_flush,
        .send=mock_send, .receive=mock_receive};
    assert(dp_meter_transaction(&io, 0x26, 3, &value) && value == 0x010203);
    mock = (mock_io_t){.reply_count=0};
    assert(!dp_meter_transaction(&io, 0x26, 3, &value) && mock.step == 3);
    mock = (mock_io_t){.reply_count=2};
    assert(!dp_meter_transaction(&io, 0x26, 3, &value));
    mock = (mock_io_t){.reply_count=4, .checksum=0x2f};
    assert(!dp_meter_transaction(&io, 0x26, 3, &value));
    mock = (mock_io_t){.reply_count=4, .checksum=0x2e, .extra=true};
    assert(!dp_meter_transaction(&io, 0x26, 3, &value));
    mock = (mock_io_t){.flush_fail=true};
    assert(!dp_meter_transaction(&io, 0x26, 3, &value) && mock.step == 1);
    mock = (mock_io_t){.send_fail=true};
    assert(!dp_meter_transaction(&io, 0x26, 3, &value) && mock.step == 2);
    assert(value == 0x010203);
    mock = (mock_io_t){.reply_count=4, .checksum=0x2e};
    assert(dp_meter_transaction(&io, 0x26, 3, &value));
    fake_t fake = {0};
    dp_meter_sweep(&s, fake_read, &fake);
    assert(s.status == DP_METER_FRESH && fake.calls == 15);
    for (unsigned i = 1; i <= 15; ++i) {
        fake = (fake_t){.fail_at = i};
        dp_meter_sweep(&s, fake_read, &fake);
        assert(s.status == DP_METER_INVALID && fake.calls == i);
        assert(dp_meter_values(&s).voltage_reason);
        fake = (fake_t){0};
        dp_meter_sweep(&s, fake_read, &fake);
        assert(s.status == DP_METER_FRESH);
    }
    fake = (fake_t){.change = true};
    dp_meter_sweep(&s, fake_read, &fake);
    assert(s.status == DP_METER_INVALID);
    dp_meter_tx_diag_t tx;
    mock = (mock_io_t){.reply_count=4, .checksum=0x2f};
    assert(!dp_meter_transaction_observed(&io, 0x26, 3, &value, &tx));
    assert(tx.result == DP_METER_TX_CHECKSUM && tx.received == 4 &&
           tx.reply[3] == 0x2f && tx.expected_checksum == 0x2e);
    mock = (mock_io_t){.reply_count=4, .checksum=0x2e, .extra=true};
    assert(!dp_meter_transaction_observed(&io, 0x26, 3, &value, &tx));
    assert(tx.result == DP_METER_TX_TRAILING && tx.guard_byte == 0xff);
    mock = (mock_io_t){.reply_count=0};
    assert(!dp_meter_transaction_observed(&io, 0x26, 3, &value, &tx));
    assert(tx.result == DP_METER_TX_TIMEOUT && !tx.guard_attempted);
    mock = (mock_io_t){.reply_count=-1};
    assert(!dp_meter_transaction_observed(&io, 0x26, 3, &value, &tx));
    assert(tx.result == DP_METER_TX_RX_ERROR);
    mock = (mock_io_t){.reply_count=2};
    assert(!dp_meter_transaction_observed(&io, 0x26, 3, &value, &tx));
    assert(tx.result == DP_METER_TX_LENGTH);
    mock = (mock_io_t){.flush_fail=true};
    assert(!dp_meter_transaction_observed(&io, 0x26, 3, &value, &tx));
    assert(tx.result == DP_METER_TX_FLUSH);
    mock = (mock_io_t){.send_fail=true};
    assert(!dp_meter_transaction_observed(&io, 0x26, 3, &value, &tx));
    assert(tx.result == DP_METER_TX_SEND);
    assert(!dp_meter_transaction_observed(&io, 0x42, 2, &value, &tx));
    assert(tx.result == DP_METER_TX_ARGUMENT);
    mock = (mock_io_t){.reply_count=4, .checksum=0x2e, .guard_error=true};
    assert(!dp_meter_transaction_observed(&io, 0x26, 3, &value, &tx));
    assert(tx.result == DP_METER_TX_GUARD_ERROR && tx.guard_result == -1);
    dp_meter_sweep_diag_t diag;
    for (unsigned i = 1; i <= 15; ++i) {
        fake = (fake_t){.fail_at=i};
        dp_meter_sweep_observed(&s, fake_read, &fake, &diag);
        const unsigned mask = i == 4 ? 0x0b : (1u << (i-1))-1;
        assert(diag.valid_mask == mask && !diag.mismatch_mask);
        assert(s.status == DP_METER_INVALID && fake.calls == i);
    }
    fake = (fake_t){.change=true};
    dp_meter_sweep_observed(&s, fake_read, &fake, &diag);
    assert(diag.valid_mask == 0x7fff && diag.mismatch_mask == 1);
    assert(s.status == DP_METER_INVALID && diag.reread[0] == 1);
    fake = (fake_t){0};
    dp_meter_sweep_observed(&s, fake_read, &fake, &diag);
    assert(diag.valid_mask == 0x7fff && !diag.mismatch_mask && s.status == DP_METER_FRESH);
    for (unsigned i = 0; i <= DP_METER_STOCK_BURST_COUNT; ++i) {
        fake = (fake_t){.fail_at=i};
        unsigned expected = i ? 0x3fu ^ (1u << (i-1)) : 0x3fu;
        assert(dp_meter_stock_burst(stock_read, &fake) == expected);
        assert(fake.calls == DP_METER_STOCK_BURST_COUNT);
    }
    const dp_meter_io_t stock_io = {.ctx=&mock, .send=stock_send, .receive=stock_receive};
    mock = (mock_io_t){.reply_count=4,.checksum=0x2e};
    assert(dp_meter_stock_transaction(&stock_io,0x26,3,&value,&tx));
    assert(mock.step == 2 && !tx.guard_attempted && value == 0x010203);
    mock = (mock_io_t){.reply_count=0};
    assert(!dp_meter_stock_transaction(&stock_io,0x26,3,&value,&tx) && tx.result==DP_METER_TX_TIMEOUT);
    mock = (mock_io_t){.reply_count=4,.checksum=0x2f};
    assert(!dp_meter_stock_transaction(&stock_io,0x26,3,&value,&tx) && tx.result==DP_METER_TX_CHECKSUM);
    mock = (mock_io_t){0};
    assert(!dp_meter_stock_transaction(&stock_io,0x28,3,&value,&tx) && mock.step==0);
    assert(!dp_meter_stock_transaction(&stock_io,0x42,2,&value,&tx) && mock.step==0);
    return 0;
}
