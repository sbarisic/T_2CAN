#pragma once
#include "gateway.hpp"

namespace gw {
enum class ElmMode : uint8_t { Virtual, Physical, Hybrid };
struct Elm;
struct ElmSource {
    virtual ~ElmSource() = default;
    virtual bool custom(uint16_t did, uint16_t &value) = 0;
    virtual void query(Elm &session, const uint8_t *request, int n) = 0;
    virtual int rate() const { return 500000; }
    virtual bool silent() const { return true; }
    virtual bool counters(int &tx, int &rx) { return false; }
    virtual int recall() const { return 0; }
    virtual void remember(int value) {}
};
// One interpreter per connection. Only its worker task can call the interpreter.
struct Elm {
    struct Settings {
        bool echo = true, spaces = true, headers = false, lf = false, caf = true, automatic = true;
        bool allowLong = false, dlc = false, variable = false, replies = true, confirm = true;
        bool flow = true, silent = true, memory = true, customHeader = false;
        bool active = false;
        Time activity = 0;
        uint8_t inactivity = 0;
        uint8_t dump[12]{}, dumpSize = 0;
        int protocol = 6, tx = 0x7df, priority = 0x18, tester = 0xf1;
        int address = -1, receiveAddress = -1, filter = 0, mask = 0, receiver = -1, transmitter = -1;
        int fcMode = 0, fcHeader = -1, fcLen = 0;
        uint8_t fcData[5]{};
        int timeout = 200, multiplier = 1, adaptive = 1, learned = 0;
        int waitMs() const { return adaptive && learned ? learned : timeout * multiplier; }
        void observe(Time elapsedUs);
        bool extended() const { return protocol == 7 || protocol == 9; }
        int rate() const { return protocol >= 8 ? 250000 : 500000; }
        int addressIn() const { return receiveAddress < 0 ? tester : receiveAddress; }
        int prefix() const { return address >= 0 ? 1 : 0; }
        int functionalId() const { return extended() ? (priority << 24) | 0xdb3300 | tester : 0x7df; }
        int directedId(int ecu) const {
            return extended() ? (priority << 24) | 0xda0000 | (ecu << 8) | tester : 0x7e0 + ecu;
        }
        int replyId(int ecu) const {
            return extended() ? (priority << 24) | 0xda0000 | (tester << 8) | ecu : 0x7e8 + ecu;
        }
        int directedEcu() const;
        bool accepts(int id) const;
        bool flowFrame(Frame &f, int ecu, bool first) const;
        void select(int value, int rate);
    } settings;
    char input[100]{}, last[100]{}, output[6144]{};
    unsigned used = 0, size = 0;
    bool bad = false, full = false, monitoring = false, canError = false, skipLf = false;
    int responses = 0, wanted = 0, monitorRx = -1, monitorTx = -1;
    void reset(ElmSource &source);
    void record(const Frame &f);
    bool feed(char c);
    void execute(ElmSource &source, const Emu &cache, Time now, ElmMode mode);
    void response(int id, const uint8_t *bytes, int n);
    void monitorFrame(const Frame &frame);
    void stopMonitor(bool overflow = false);
    void printFrame(const Frame &frame, int count);

  private:
    void at(const char *cmd, const Emu &cache, Time now, ElmSource &src);
    void obd(char *cmd, ElmSource &source, const Emu &cache, Time now, ElmMode mode);
    void put(const char *s);
    void line(const char *s);
    void number(int n, int digits);
    void header(int id, int dlc);
};

// One bounded ISO-TP exchange shared by both ELM transports. CAN dispatcher
// and worker access it under the core lock. No radio I/O in the dispatcher.
struct ElmExchange {
    struct Answer {
        int ecu = -1, total = 0, used = 0, sn = 1, block = 0;
        bool pending = false, done = false, failed = false;
        Time first = 0, expires = 0;
        Frame fc{};
        struct Part {
            uint8_t dlc, used, data[8];
        };
        Part frames[1 + MaxPdu / 6]{};
        int parts = 0;
        uint8_t bytes[MaxPdu]{};
    } answers[MaxLinks];
    Elm::Settings c;
    int count = 0, length = 0, limit = 0;
    uint8_t request[8]{}, bus = 0;
    uint32_t command = 0;
    bool active = false, failed = false, waitingFC = false, sendTail = false, sent = false;
    Time deadline = 0, sentAt = 0, hardStop = 0;
    bool owns(Key k) const;
    bool begin(const Elm &elm, uint8_t channel, const uint8_t *q, int n, uint32_t cmd, Time now, Port &port);
    void receive(const Frame &f);
    void tick(Time now, Port &port);
    void finish(Elm &elm);
};
} // namespace gw
