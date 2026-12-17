#include "record/proc.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "record/path_utf8.h"

#if !defined(_WIN32)
#include <csignal>
#include <unistd.h>
#endif

namespace vj::rec {

namespace {

namespace fs = std::filesystem;

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// A write into a pipe whose reader died must come back as a failed write, not kill the app with SIGPIPE.
void ignoreSigpipeOnce()
{
#if !defined(_WIN32)
    static std::once_flag once;
    std::call_once(once, [] { std::signal(SIGPIPE, SIG_IGN); });
#endif
}

// SDL's process pipes are non-blocking: a read or write with nothing to do returns 0 with NOT_READY.
// Reads `io` until EOF/error, or until `stop` is set and the pipe has nothing more to give.  Once the child has
// exited all its output is already in the pipe, so setting `stop` after that loses nothing; and a grandchild that
// inherited the pipe cannot keep the reader alive.
void drain(SDL_IOStream* io, const std::atomic<bool>& stop, const std::function<void(const char*, size_t)>& sink)
{
    char buf[4096];
    for (;;) {
        const size_t n = SDL_ReadIO(io, buf, sizeof buf);
        if (n) sink(buf, n);
        const SDL_IOStatus st = SDL_GetIOStatus(io);
        if (st == SDL_IO_STATUS_EOF || st == SDL_IO_STATUS_ERROR) return;
        if (n) continue;
        if (stop.load()) return;
        sleepMs(2);
    }
}

SDL_Process* createProcess(const std::vector<std::string>& argv, SDL_ProcessIO in, SDL_ProcessIO out, std::string& err)
{
    if (argv.empty() || argv[0].empty()) {
        err = "no program to run";
        return nullptr;
    }
    ignoreSigpipeOnce();
    std::vector<const char*> args;
    for (const std::string& a : argv) args.push_back(a.c_str());
    args.push_back(nullptr);

    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, const_cast<char**>(reinterpret_cast<const char* const*>(args.data())));
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, in);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, out);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_Process* p = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!p) err = SDL_GetError();
    return p;
}

SDL_IOStream* stderrOf(SDL_Process* p)
{
    return static_cast<SDL_IOStream*>(SDL_GetPointerProperty(SDL_GetProcessProperties(p), SDL_PROP_PROCESS_STDERR_POINTER, nullptr));
}

}  // namespace

ProcResult runCapture(const std::vector<std::string>& argv, int timeoutMs, const std::atomic<bool>* cancel)
{
    ProcResult r;
    std::string err;
    SDL_Process* p = createProcess(argv, SDL_PROCESS_STDIO_NULL, SDL_PROCESS_STDIO_APP, err);
    if (!p) {
        r.err = err;
        return r;
    }
    r.started = true;

    std::atomic<bool> stop{false};
    SDL_IOStream* outIo = SDL_GetProcessOutput(p);
    SDL_IOStream* errIo = stderrOf(p);
    std::thread outT([&] { if (outIo) drain(outIo, stop, [&](const char* d, size_t n) { r.out.append(d, n); }); });
    std::thread errT([&] { if (errIo) drain(errIo, stop, [&](const char* d, size_t n) { r.err.append(d, n); }); });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs < 0 ? 0 : timeoutMs);
    int code = -1;
    bool exited = false;
    for (;;) {
        if (SDL_WaitProcess(p, false, &code)) {
            exited = true;
            break;
        }
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            r.cancelled = true;
            break;
        }
        if (timeoutMs >= 0 && std::chrono::steady_clock::now() >= deadline) break;
        sleepMs(5);
    }
    if (!exited) {
        SDL_KillProcess(p, true);
        SDL_WaitProcess(p, true, &code);   // reap: no zombie
        r.timedOut = !r.cancelled;
    } else {
        r.exitCode = code;
    }
    stop = true;
    outT.join();
    errT.join();
    SDL_DestroyProcess(p);
    return r;
}

struct Child::Impl {
    std::mutex mu;                      // guards proc, exited, exitCode and the reader's join
    SDL_Process* proc = nullptr;
    bool exited = false;
    int exitCode = -1;
    SDL_IOStream* in = nullptr;         // owned by proc; used only by the feeding thread
    SDL_IOStream* streamOut = nullptr;  // spawnStreaming: owned by proc; read only by the owner's thread (readOut)
    std::atomic<bool> aborted{false};
    std::atomic<bool> stopReader{false};
    std::thread reader, outReader;      // stderr, and (spawnReading) stdout
    mutable std::mutex errMu;
    std::string errBuf;
    bool errCut = false;                // the front of errBuf was dropped: its first line may be a fragment
    std::mutex outMu;
    std::string outBuf;

    static constexpr size_t kErrCap = 64 * 1024;

    // Callers hold mu.
    bool pollExitLocked()
    {
        if (!proc) return false;
        if (exited) return true;
        int code = -1;
        if (SDL_WaitProcess(proc, false, &code)) {
            exited = true;
            exitCode = code;
        }
        return exited;
    }
    void joinReaderLocked()
    {
        stopReader = true;
        if (reader.joinable()) reader.join();
        if (outReader.joinable()) outReader.join();
    }
};

Child::Child() : impl_(new Impl) {}

Child::~Child()
{
    kill();
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->joinReaderLocked();
    if (impl_->proc) SDL_DestroyProcess(impl_->proc);   // closes whatever pipe ends are still open
    impl_->proc = nullptr;
    impl_->in = nullptr;
    impl_->streamOut = nullptr;
}

bool Child::spawn(const std::vector<std::string>& argv, std::string& err) { return spawnImpl(argv, err, false); }
bool Child::spawnReading(const std::vector<std::string>& argv, std::string& err) { return spawnImpl(argv, err, true); }
bool Child::spawnStreaming(const std::vector<std::string>& argv, std::string& err) { return spawnImpl(argv, err, true, true); }

size_t Child::readOut(void* buf, size_t size, bool& eof)
{
    eof = false;
    SDL_IOStream* io = impl_->streamOut;
    if (!io) {
        eof = true;
        return 0;
    }
    const size_t n = SDL_ReadIO(io, buf, size);   // the pipe is non-blocking: nothing to take is 0 with NOT_READY
    if (n == 0) {
        const SDL_IOStatus st = SDL_GetIOStatus(io);
        eof = st == SDL_IO_STATUS_EOF || st == SDL_IO_STATUS_ERROR;
    }
    return n;
}

std::string Child::takeStdout()
{
    std::lock_guard<std::mutex> g(impl_->outMu);
    std::string s;
    s.swap(impl_->outBuf);
    return s;
}

bool Child::spawnImpl(const std::vector<std::string>& argv, std::string& err, bool readStdout, bool streamStdout)
{
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lk(m.mu);
    if (m.proc) {
        err = "already spawned";
        return false;
    }
    SDL_Process* p = createProcess(argv, readStdout ? SDL_PROCESS_STDIO_NULL : SDL_PROCESS_STDIO_APP,
                                   readStdout ? SDL_PROCESS_STDIO_APP : SDL_PROCESS_STDIO_NULL, err);
    if (!p) return false;
    m.proc = p;
    m.in = readStdout ? nullptr : SDL_GetProcessInput(p);
    SDL_IOStream* errIo = stderrOf(p);
    SDL_IOStream* outIo = readStdout ? SDL_GetProcessOutput(p) : nullptr;
    if ((!readStdout && !m.in) || !errIo || (readStdout && !outIo)) {
        err = "the child's pipes were not created";
        SDL_KillProcess(p, true);
        SDL_WaitProcess(p, true, nullptr);
        SDL_DestroyProcess(p);
        m.proc = nullptr;
        m.in = nullptr;
        return false;
    }
    m.reader = std::thread([this, errIo] {
        Impl& s = *impl_;
        drain(errIo, s.stopReader, [&s](const char* d, size_t n) {
            std::lock_guard<std::mutex> g(s.errMu);
            s.errBuf.append(d, n);
            if (s.errBuf.size() > Impl::kErrCap) {
                s.errBuf.erase(0, s.errBuf.size() - Impl::kErrCap);
                s.errCut = true;
            }
        });
    });
    if (streamStdout) m.streamOut = outIo;   // the owner reads it itself: no thread
    else if (outIo) {
        try {
            m.outReader = std::thread([this, outIo] {
                Impl& s = *impl_;
                drain(outIo, s.stopReader, [&s](const char* d, size_t n) {
                    std::lock_guard<std::mutex> g(s.outMu);
                    s.outBuf.append(d, n);
                    if (s.outBuf.size() > Impl::kErrCap) s.outBuf.erase(0, s.outBuf.size() - Impl::kErrCap);
                });
            });
        } catch (const std::exception&) {
            err = "could not start a reader thread";
            SDL_KillProcess(p, true);
            SDL_WaitProcess(p, true, nullptr);
            m.joinReaderLocked();
            SDL_DestroyProcess(p);
            m.proc = nullptr;
            return false;
        }
    }
    return true;
}

bool Child::write(const void* data, size_t size) { return write(data, size, nullptr); }

bool Child::write(const void* data, size_t size, const std::atomic<bool>* cancel)
{
    Impl& m = *impl_;
    if (!m.in || m.aborted.load()) return false;
    const char* p = static_cast<const char*>(data);
    // A full pipe holds 16..64 KB and a picture is megabytes: waiting a whole millisecond per refill would cap a 1280x960 stream at about
    // 15 pictures a second however fast the child is.  Wait the shortest time first and back off to the millisecond while nothing moves.
    int waitUs = 50, spins = 0;
    while (size > 0) {
        const size_t n = SDL_WriteIO(m.in, p, size);
        p += n;
        size -= n;
        if (size == 0) break;
        const SDL_IOStatus st = SDL_GetIOStatus(m.in);
        if (st != SDL_IO_STATUS_NOT_READY && st != SDL_IO_STATUS_READY) return false;   // EPIPE etc.: the child closed its end
        if (n > 0) {
            waitUs = 50;
            spins = 0;
            continue;
        }
        // The pipe is full.  Give up if abort() killed the child or the caller cancels; otherwise wait for room.
        if (m.aborted.load() || (cancel && cancel->load(std::memory_order_relaxed))) return false;
        if (spins < 64) {   // the child usually has room again within microseconds: give the CPU away, do not sleep
            ++spins;
            std::this_thread::yield();
            continue;
        }
        {   // Only a wait long enough to sleep asks whether the child is gone (a waitpid under the lock): a child that closed its pipe is
            // already found by the write's own error above, so the yields above do not pay for it.
            std::lock_guard<std::mutex> lk(m.mu);
            if (m.pollExitLocked()) return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(waitUs));
        waitUs = waitUs < 500 ? waitUs * 2 : 1000;
    }
    return !m.aborted.load();
}

void Child::closeInput()
{
    Impl& m = *impl_;
    if (!m.in) return;
    SDL_IOStream* io = m.in;
    m.in = nullptr;
    SDL_CloseIO(io);   // SDL clears its stdin property, so SDL_DestroyProcess does not close it twice
}

bool Child::wait(int timeoutMs, int& exitCode)
{
    Impl& m = *impl_;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs < 0 ? 0 : timeoutMs);
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(m.mu);
            if (!m.proc) return false;
            if (m.pollExitLocked()) {
                m.joinReaderLocked();   // the child is gone: take the rest of its stderr
                exitCode = m.exitCode;
                return true;
            }
        }
        if (timeoutMs >= 0 && std::chrono::steady_clock::now() >= deadline) return false;
        sleepMs(5);
    }
}

void Child::kill()
{
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lk(m.mu);
    if (!m.proc) return;
    if (!m.pollExitLocked()) {
        SDL_KillProcess(m.proc, true);
        int code = -1;
        SDL_WaitProcess(m.proc, true, &code);   // reap
        m.exited = true;
        m.exitCode = code;
    }
    m.joinReaderLocked();
}

void Child::abort()
{
    Impl& m = *impl_;
    m.aborted = true;
    std::lock_guard<std::mutex> lk(m.mu);
    if (m.proc && !m.exited) SDL_KillProcess(m.proc, true);   // the owner reaps it in wait()/kill()/~Child
}

std::string Child::stderrTail(size_t maxLines) const
{
    std::string copy;
    bool cut = false;
    {
        std::lock_guard<std::mutex> g(impl_->errMu);
        copy = impl_->errBuf;
        cut = impl_->errCut;
    }
    if (cut) {   // the buffer starts mid-line: that fragment could be the end of an address with a key in it, which nothing downstream could recognise
        const size_t nl = copy.find_first_of("\r\n");
        copy.erase(0, nl == std::string::npos ? copy.size() : nl);
    }
    // ffmpeg's progress line ends in \r, so \r separates lines like \n does.
    std::vector<std::string> lines;
    std::string cur;
    for (char c : copy) {
        if (c == '\n' || c == '\r') {
            if (!cur.empty()) lines.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) lines.push_back(cur);
    const size_t first = lines.size() > maxLines ? lines.size() - maxLines : 0;
    std::string out;
    for (size_t i = first; i < lines.size(); ++i) {
        if (!out.empty()) out += '\n';
        out += lines[i];
    }
    return out;
}

std::string sanitizedStderrTail(const Child& c, size_t maxLines, size_t maxBytes)
{
    std::string t = c.stderrTail(maxLines);
    for (char& ch : t) {
        const unsigned char u = (unsigned char)ch;
        if (u < 0x20 && ch != '\n') ch = '?';
        else if (u == 0x7f) ch = '?';
    }
    if (t.size() > maxBytes) {
        t.erase(0, t.size() - maxBytes);
        size_t nl = t.find('\n');
        if (nl != std::string::npos && nl < 80) t.erase(0, nl + 1);
        t.insert(0, "...");
    }
    while (!t.empty() && (t.back() == '\n' || t.back() == ' ')) t.pop_back();
    return t;
}

bool isExecutableFile(const std::string& path)
{
    std::error_code ec;
    if (!fs::is_regular_file(pathFromUtf8(path), ec)) return false;   // follows symlinks
#if defined(_WIN32)
    return true;
#else
    return ::access(path.c_str(), X_OK) == 0;
#endif
}

std::string envUtf8(const char* name)
{
#if defined(_WIN32)
    const char* v = SDL_GetEnvironmentVariable(SDL_GetEnvironment(), name);   // UTF-8; the C library's getenv is the ANSI code page
#else
    const char* v = std::getenv(name);
#endif
    return v ? std::string(v) : std::string();
}

std::vector<std::string> pathDirs()
{
    std::vector<std::string> dirs;
    const std::string pathVar = envUtf8("PATH");
    if (pathVar.empty()) return dirs;
    const char* env = pathVar.c_str();
#if defined(_WIN32)
    const char sep = ';';
#else
    const char sep = ':';
#endif
    std::string cur;
    for (const char* c = env;; ++c) {
        if (*c == sep || *c == '\0') {
            if (!cur.empty()) dirs.push_back(cur);
            cur.clear();
            if (*c == '\0') break;
        } else {
            cur += *c;
        }
    }
    return dirs;
}

std::string findExecutable(const std::string& name, const std::vector<std::string>& dirs)
{
#if defined(_WIN32)
    static const char* const kExts[] = {".exe", ".cmd", ".bat", ""};
#else
    static const char* const kExts[] = {""};
#endif
    for (const std::string& d : dirs) {
        if (d.empty()) continue;
        for (const char* ext : kExts) {
            const std::string cand = pathToUtf8(pathFromUtf8(d) / (name + ext));
            if (isExecutableFile(cand)) return cand;
        }
    }
    return {};
}

}  // namespace vj::rec
