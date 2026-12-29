#pragma once
#include "gateway.hpp"

namespace gw {
enum class ElmMode : uint8_t { Virtual, Physical, Hybrid };
struct Elm;
struct ElmSource {
    virtual ~ElmSource() = default;
    virtual bool custom(uint16_t did, uint16_t &value) = 0;
    virtual void query(Elm &session, const uint8_t *request, int n) = 0;
};
// One interpreter per connection. Only its worker task can call the interpreter.
struct Elm {
    struct Settings {
        bool echo = true, spaces = true, headers = false, lf = false, caf = true, automatic = true;
        int tx = 0x7df, rx = -1, timeout = 200;
    } settings;
    char input[100]{}, last[100]{}, output[4096]{};
    unsigned used = 0, size = 0;
    bool bad = false, full = false;
    int responses = 0, wanted = 0;
    bool feed(char c);
    void execute(ElmSource &source, const Emu &cache, Time now, ElmMode mode);
    void response(int id, const uint8_t *bytes, int n);

  private:
    void at(const char *cmd, const Emu &cache, Time now);
    void obd(char *cmd, ElmSource &source, const Emu &cache, Time now, ElmMode mode);
    void put(const char *s);
    void line(const char *s);
};
} // namespace gw
