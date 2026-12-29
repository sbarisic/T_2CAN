#include "system.hpp"
#include "mcp_tx.hpp"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_twai_onchip.h"
#include "esp_twai.h"
#include <algorithm>
#ifndef BENCH_TEST
#define BENCH_TEST 0
#endif
Status status[2];
QueueHandle_t input;
std::atomic<uint32_t> gapMask{};
namespace {
constexpr gpio_num_t irq = GPIO_NUM_8, rst = GPIO_NUM_9;
spi_device_handle_t spi;
twai_node_handle_t tw;
twai_frame_t twFrame{};
Frame pending[2]{};
Source owners[2]{};
bool busy[2]{};
struct Confirmation {
    uint32_t cmd = 0;
    int result = 0;
} ack[2];
std::atomic<int> done{};
TaskHandle_t mcpTask;
std::recursive_mutex hardware;

bool exchange(uint8_t *d, int n) {
    uint8_t rx[16]{};
    spi_transaction_t t{};
    t.length = n * 8;
    t.tx_buffer = d;
    t.rx_buffer = rx;
    if (spi_device_polling_transmit(spi, &t) != ESP_OK) {
        status[0].error++;
        return false;
    }
    memcpy(d, rx, n);
    return true;
}
bool writeReg(uint8_t a, uint8_t v) {
    uint8_t p[] = {2, a, v};
    return exchange(p, sizeof p);
}
bool tryReadReg(uint8_t a, uint8_t &value) {
    uint8_t p[] = {3, a, 0};
    if (!exchange(p, sizeof p))
        return false;
    value = p[2];
    return true;
}
uint8_t readReg(uint8_t a) {
    uint8_t value;
    return tryReadReg(a, value) ? value : 0xff;
}
bool modify(uint8_t a, uint8_t mask, uint8_t v) {
    uint8_t p[] = {5, a, mask, v};
    return exchange(p, sizeof p);
}
bool mcpStart(bool loop) {
    gpio_set_level(rst, 0);
    esp_rom_delay_us(50);
    gpio_set_level(rst, 1);
    esp_rom_delay_us(2000);
    if ((readReg(0xe) & 0xe0) != 0x80)
        return false;
    int rate = cfg.bitrate[0];
    // 16 MHz, 16 time quanta (8 at 1 Mbit/s), SJW=1.
    int prescale = rate == 1000000 ? 1 : rate == 33333 ? 15 : 500000 / rate;
    writeReg(0x2a, prescale - 1);
    writeReg(0x29, rate == 1000000 ? 0x91 : 0xb4);
    writeReg(0x28, rate == 1000000 ? 1 : 2);
    writeReg(0x60, 0x64);
    writeReg(0x70, 0x60); // receive all, roll RXB0 into RXB1
    writeReg(0x2c, 0);
    writeReg(0x2b, mcp::interrupts);
    uint8_t mode = loop ? 0x40 : cfg.listen[0] ? 0x60 : 0;
    writeReg(0xf, mode | 8); // one-shot TX
    for (int i = 0; i < 20; i++) {
        if ((readReg(0xe) & 0xe0) == mode)
            return readReg(0x2a) == prescale - 1;
        esp_rom_delay_us(100);
    }
    return false;
}
bool mcpSend(const Frame &f) {
    uint32_t id = f.key.id;
    uint8_t p[14] = {0x40};
    if (f.key.ext) {
        p[1] = id >> 21;
        p[2] = ((id >> 13) & 0xe0) | 8 | ((id >> 16) & 3);
        p[3] = id >> 8;
        p[4] = id;
    } else {
        p[1] = id >> 3;
        p[2] = (id & 7) << 5;
    }
    p[5] = f.len | (f.rtr ? 0x40 : 0);
    memcpy(p + 6, f.data, f.len);
    uint8_t rts = 0x81;
    return exchange(p, 6 + f.len) && exchange(&rts, 1);
}
bool mcpRead(int buf, Frame &f) {
    uint8_t p[14] = {uint8_t(buf ? 0x94 : 0x90)};
    if (!exchange(p, 14))
        return false;
    f.at = esp_timer_get_time();
    f.key.ext = p[2] & 8;
    uint32_t id = (p[1] << 3) | (p[2] >> 5);
    if (f.key.ext)
        id = (id << 18) | ((p[2] & 3) << 16) | (p[3] << 8) | p[4];
    f.key.id = id;
    f.rtr = f.key.ext ? (p[5] & 0x40) : (p[2] & 0x10);
    f.len = std::min<int>(p[5] & 15, 8);
    memcpy(f.data, p + 6, f.len);
    return true;
}
void complete(int b, bool ok) {
    if (!busy[b])
        return;
    if (ok)
        status[b].tx++;
    else
        status[b].error++;
    if (ack[b].cmd && owners[b] == Source::Api && ack[b].cmd == pending[b].command && ack[b].result >= 0)
        ack[b].result = ok ? 1 : -1;
    captureTx(pending[b], ok);
    device.log(owners[b], ok ? "tx" : "failed", "", &pending[b]);
    busy[b] = false;
}
void retireMcpTx() {
    auto result = mcp::completion(tryReadReg);
    if (result != mcp::Result::pending && modify(0x2c, mcp::txFlag, 0))
        complete(0, result == mcp::Result::sent);
}
void mcpInterrupt(void *) {
    BaseType_t wake = pdFALSE;
    vTaskNotifyGiveFromISR(mcpTask, &wake);
    if (wake)
        portYIELD_FROM_ISR();
}
void drain(void *) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, 1);
        for (int i = 0; i < 32 && status[0].ready; i++) {
            Guard g(hardware);
            if (gpio_get_level(irq))
                break;
            uint8_t flags;
            if (!tryReadReg(0x2c, flags))
                break;
            // MERRF can stay latched with no enabled interrupt pending.
            flags &= mcp::interrupts;
            if (!flags)
                break;
            if (flags & 0x20) {
                uint8_t e;
                if (!tryReadReg(0x2d, e))
                    break;
                if (e & 0xc0) {
                    status[0].overflow++;
                    gapMask.fetch_or(1);
                    modify(0x2d, 0xc0, 0);
                }
                if (e & 0x20) {
                    status[0].ready = false;
                    status[0].busOff++;
                    gapMask.fetch_or(1);
                    complete(0, false);
                }
                status[0].error++;
                modify(0x2c, 0x20, 0);
            }
            for (int j = 0; j < 2; j++)
                if (flags & (1 << j)) {
                    Frame f{};
                    if (mcpRead(j, f)) {
                        f.seq = ++status[0].rx;
                        if (!xQueueSend(input, &f, 0)) {
                            status[0].lost++;
                            gapMask.fetch_or(1);
                        }
                    }
                }
            if (flags & mcp::txFlag)
                retireMcpTx();
        }
        Guard g(hardware);
        // A failed one-shot may leave TXREQ clear without raising TX0IF.
        if (busy[0])
            retireMcpTx();
        int result = done.exchange(0);
        if (result)
            complete(1, result > 0);
    }
}
bool onRx(twai_node_handle_t h, const twai_rx_done_event_data_t *, void *) {
    Frame f{};
    twai_frame_t rx{};
    rx.buffer = f.data;
    rx.buffer_len = 8;
    if (twai_node_receive_from_isr(h, &rx) != ESP_OK) {
        status[1].error++;
        gapMask.fetch_or(2);
        return false;
    }
    f.at = esp_timer_get_time();
    f.key = {rx.header.id, 1, bool(rx.header.ide)};
    f.rtr = rx.header.rtr;
    f.len = std::min<int>(rx.header.dlc, 8);
    f.seq = ++status[1].rx;
    BaseType_t wake = pdFALSE;
    if (!xQueueSendFromISR(input, &f, &wake)) {
        status[1].lost++;
        gapMask.fetch_or(2);
    }
    return wake == pdTRUE;
}
bool onTx(twai_node_handle_t, const twai_tx_done_event_data_t *e, void *) {
    done.store(e->is_tx_success ? 1 : -1);
    return false;
}
bool onState(twai_node_handle_t, const twai_state_change_event_data_t *e, void *) {
    if (e->new_sta == TWAI_ERROR_BUS_OFF) {
        status[1].ready = false;
        status[1].busOff++;
        gapMask.fetch_or(2);
    }
    return false;
}
bool onError(twai_node_handle_t, const twai_error_event_data_t *, void *) {
    status[1].error++;
    return false;
}
void closeTw() {
    if (!tw)
        return;
    twai_node_status_t st{};
    if (twai_node_get_info(tw, &st, nullptr) == ESP_OK && st.state != TWAI_ERROR_BUS_OFF)
        twai_node_disable(tw);
    if (twai_node_delete(tw) == ESP_OK)
        tw = nullptr;
    done = 0;
}
bool startTw(bool loop) {
    if (tw)
        return false;
    twai_onchip_node_config_t c{};
    c.io_cfg.tx = cfg.external ? GPIO_NUM_4 : GPIO_NUM_7;
    c.io_cfg.rx = cfg.external ? GPIO_NUM_5 : GPIO_NUM_6;
    c.io_cfg.quanta_clk_out = c.io_cfg.bus_off_indicator = GPIO_NUM_NC;
    c.bit_timing.bitrate = cfg.bitrate[1];
    c.tx_queue_depth = 1;
    c.flags.enable_listen_only = !loop && cfg.listen[1];
    c.flags.enable_self_test = loop;
    c.flags.enable_loopback = loop;
    c.fail_retry_cnt = 0;
    twai_event_callbacks_t cb{};
    cb.on_rx_done = onRx;
    cb.on_tx_done = onTx;
    cb.on_error = onError;
    cb.on_state_change = onState;
    if (twai_new_node_onchip(&c, &tw) != ESP_OK)
        return false;
    if (twai_node_register_event_callbacks(tw, &cb, nullptr) != ESP_OK || twai_node_enable(tw) != ESP_OK) {
        closeTw();
        return false;
    }
    return true;
}
bool twSend(Frame &f) {
    twFrame = {};
    twFrame.header.id = f.key.id;
    twFrame.header.ide = f.key.ext;
    twFrame.header.rtr = f.rtr;
    twFrame.header.dlc = f.len;
    twFrame.buffer = f.data;
    twFrame.buffer_len = f.len;
    return twai_node_transmit(tw, &twFrame, 0) == ESP_OK;
}
#if BENCH_TEST
void bench() {
    const bool a = mcpStart(true), b = startTw(true);
    for (bool ext : {false, true}) {
        Frame probe{{ext ? 0x102ca040U : 0x601U, 0, ext}, 0, 0, 0, 8, {1, 2, 3, 4, 5, 6, 7, 8}}, rx{};
        bool ok = a && mcpSend(probe);
        vTaskDelay(10);
        ok = ok && (readReg(0x2c) & 1) && mcpRead(0, rx) && rx.key == probe.key && rx.len == 8 &&
             !memcmp(rx.data, probe.data, 8);
        ESP_LOGI("bench", "MCP2515 internal %s %s", ext ? "extended" : "standard", ok ? "PASS" : "FAIL");
        probe.key.bus = 1;
        pending[1] = probe;
        ok = b && twSend(pending[1]) && xQueueReceive(input, &rx, 100) && rx.key == probe.key &&
             rx.len == 8 && !memcmp(rx.data, probe.data, 8);
        ESP_LOGI("bench", "TWAI self reception %s %s", ext ? "extended" : "standard", ok ? "PASS" : "FAIL");
    }
    closeTw();
    xQueueReset(input);
}
#endif
} // namespace
bool validRate(int b, int r) {
    return r == 1000000 || r == 500000 || r == 250000 || r == 125000 || r == 100000 || r == 50000 ||
           r == 33333 || (b == 0 && r == 20000);
}
bool canCounters(int b, int &tx, int &rx) {
    Guard g(hardware);
    if (b == 0) {
        auto errors = status[0].error.load();
        tx = (readReg(0x2d) & 0x20) ? 256 : readReg(0x1c);
        rx = readReg(0x1d);
        return errors == status[0].error.load();
    }
    twai_node_status_t st{};
    if (!tw || twai_node_get_info(tw, &st, nullptr) != ESP_OK)
        return false;
    tx = st.state == TWAI_ERROR_BUS_OFF ? 256 : st.tx_error_count;
    rx = st.rx_error_count;
    return true;
}
void trackElmTx(int b, uint32_t command, bool confirm) {
    Guard g(hardware);
    ack[b] = {confirm ? command : 0U, 0};
}
int elmTxState(int b, uint32_t command) {
    Guard g(hardware);
    return ack[b].cmd == command ? ack[b].result : 1;
}
bool Device::transmit(const Frame &f, Source s) {
    if (!f.valid() || !enabled(f.key.bus) || s == Source::Preview || (gapMask.load() & (1U << f.key.bus)))
        return false;
    Guard g(hardware);
    int b = f.key.bus;
    if (busy[b] || !enabled(b))
        return false;
    if (ack[b].cmd && s == Source::Api && f.command == ack[b].cmd) {
        if (ack[b].result < 0)
            return false;
        ack[b].result = 0;
    }
    pending[b] = f;
    owners[b] = s;
    busy[b] = true;
    if (b ? twSend(pending[b]) : mcpSend(f))
        return true;
    busy[b] = false;
    status[b].error++;
    return false;
}
void recoverBoard(int bus) {
    Guard g(hardware);
    status[bus].ready = false;
    if (bus) {
        closeTw();
        complete(1, false);
        status[1].ready = startTw(false);
    } else {
        complete(0, false);
        status[0].ready = mcpStart(false);
    }
}
void cancelWork() {
    Guard g(hardware);
    for (int i = 0; i < 2; i++)
        if (busy[i])
            recoverBoard(i);
}
void setupBoard() {
    input = xQueueCreate(384, sizeof(Frame));
    assert(input);
    gpio_set_direction(rst, GPIO_MODE_OUTPUT);
    gpio_set_direction(irq, GPIO_MODE_INPUT);
    gpio_set_pull_mode(irq, GPIO_PULLUP_ONLY);
    spi_bus_config_t b{};
    b.mosi_io_num = 11;
    b.miso_io_num = 13;
    b.sclk_io_num = 12;
    b.quadwp_io_num = b.quadhd_io_num = -1;
    spi_device_interface_config_t d{};
    d.clock_speed_hz = 8000000;
    d.spics_io_num = 10;
    d.queue_size = 1;
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &b, SPI_DMA_DISABLED));
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &d, &spi));
#if BENCH_TEST
    bench();
#endif
    status[0].ready = mcpStart(false);
    status[1].ready = startTw(false);
    ESP_LOGI("CAN", "MCP2515=%d TWAI=%d listen=%d/%d rates=%lu/%lu", int(status[0].ready.load()),
             int(status[1].ready.load()), cfg.listen[0], cfg.listen[1], (unsigned long)cfg.bitrate[0],
             (unsigned long)cfg.bitrate[1]);
    xTaskCreatePinnedToCore(drain, "can_irq", 4096, nullptr, 21, &mcpTask, 1);
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    gpio_set_intr_type(irq, GPIO_INTR_NEGEDGE);
    gpio_isr_handler_add(irq, mcpInterrupt, nullptr);
}
