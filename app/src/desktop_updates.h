#pragma once

namespace vj {
class App;

namespace desktop_updates {
bool available(const App& app);
bool busy();
bool nightlyChannel(const App& app);
const char* downloadsUrl(const App& app);
bool start(const App& app, bool manual);
void frame(App& app);
void stop();
}
}
