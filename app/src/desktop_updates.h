#pragma once

namespace vj {
class App;

namespace desktop_updates {
bool storeManaged();
bool available(const App& app);
bool busy();
enum class Channel { Release, Candidate, Nightly };
Channel channel(const App& app);
const char* key(Channel value);
const char* downloadsUrl(const App& app);
bool start(const App& app, bool manual);
void frame(App& app);
void stop();
}
}
