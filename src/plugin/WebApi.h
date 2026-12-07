// XPTemporal - dataref writes through X-Plane's Web API, on a worker thread (see WebApi.cpp).
#pragma once
#include <string>

namespace webapi {
void start(int port);   // start the worker (XPluginEnable)
void stop();            // stop and join it (XPluginDisable)
// Queue a write; a newer call replaces an unsent older one. Never blocks.
void setDataref(const char* name, double value);
int state();            // 0 idle, 1 busy, 2 last write ok, -1 last write failed
std::string lastError();
}  // namespace webapi
