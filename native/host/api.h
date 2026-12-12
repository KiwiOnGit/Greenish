// Embedding API (--api): a WebSocket server on loopback that lets another app (an Electron / three.js host,
// a test script) drive a running ios-user: it pulls the screen as RGBA frames and sends touches, buttons,
// motion and battery state. Protocol: docs in apprt/electron/README.md (PROTOCOL section).
//
// Off unless main() calls start(). wrap() puts a Display in front of the real one (window or headless):
// present() forwards first, then copies the frame for the API only while a client is connected, so a run
// without clients pays one atomic load per frame.
//
// Security: loopback only, and every connection must carry the token (?token= in the request path).
// Without it any web page in a local browser could open ws://127.0.0.1 and drive the device.
#pragma once
#include <functional>
#include <memory>
#include <string>

#include "display.h"

namespace host::api {

struct Config {
    std::string host = "127.0.0.1";
    int port = 0;           // 0: the OS picks one (the bound port is printed as "ios-user: api ws://...")
    std::string token;      // required on connect; empty: a random one is made and printed
    int parentPid = 0;      // >0: quit when this process exits (Electron crashed: do not leave iOS running)
    std::string profile;    // "ios6.1.3:n90ap", sent in hello
    int scale = 1;          // UIKit screen scale, sent in hello
};

struct Hooks {
    DisplayCallbacks input;                            // touches / button / motion / battery
    std::function<bool(const std::string&)> savePNG;   // op png
    std::function<void()> quit;                        // op quit, parent gone
};

// Display in front of `inner`: same behaviour, frames also go to API clients.
std::unique_ptr<Display> wrap(std::unique_ptr<Display> inner, int width, int height);

// Binds and starts the accept thread. False (and a message on stderr) when the port cannot be bound.
bool start(const Config& cfg, Hooks hooks);

// Events to every connected client (best effort, never blocks the caller for long).
// exiting(): the process is about to end (code, reason); waits up to ~200 ms for the message to go out.
void exiting(int code, const char* why);
// restarting(): re-exec for an iOS reboot; the server comes back on the same port, clients reconnect.
void restarting();

}  // namespace host::api
