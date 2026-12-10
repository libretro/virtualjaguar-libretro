// A small child-process wrapper over SDL's process API, and executable lookup (#1261).
// `ffmpeg` is a user-installed program; the app only ever runs it, never an installer.
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace vj::rec {

struct ProcResult {
    bool started = false;    // the process was created
    int exitCode = -1;       // valid when started && !timedOut
    bool timedOut = false;   // killed (and reaped) because it ran past the timeout
    bool cancelled = false;  // killed (and reaped) because the caller's cancel flag was set
    std::string out, err;
};

// Runs `argv` with no stdin, captures stdout and stderr, and waits up to `timeoutMs`.  A chatty child cannot
// deadlock on a full pipe: both streams are drained on their own threads while the process runs.
// `cancel` (optional): another thread sets it to give up; the child is then killed and reaped within a few milliseconds and the
// result has `cancelled` set (and `timedOut` clear).  The flag is only read, so it may be shared with other work.
ProcResult runCapture(const std::vector<std::string>& argv, int timeoutMs, const std::atomic<bool>* cancel = nullptr);

// A long-running child with a piped stdin (the encoder is fed through it) and its stderr read continuously.
// write(), closeInput() and the destructor belong to one thread (the feeding thread).  abort() may be called from
// any thread and is safe against a concurrent write() (which it releases), closeInput(), wait() and kill().
// It is NOT safe against destruction: the owner must guarantee that no abort() call is in flight, or can start,
// once the destructor begins (join or stop every abort() caller first).
class Child {
public:
    Child();
    ~Child();  // kills and reaps a child that is still running; never leaves a zombie
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    bool spawn(const std::vector<std::string>& argv, std::string& err);   // stdin piped, stderr captured on a reader thread
    // For a child that reads nothing and reports on stdout (ffmpeg -progress pipe:1): stdin is null (write() returns false), and
    // stdout is captured on a second reader thread; take it with takeStdout().  Same ownership and threading as spawn().
    bool spawnReading(const std::vector<std::string>& argv, std::string& err);
    std::string takeStdout();                                               // what stdout produced since the last call (thread-safe; the newest 64 KiB at most)
    // For a child whose stdout is a binary stream the owner reads at its own pace (a decoder's raw pictures, #1274): stdin is null and
    // stdout is NOT drained by a thread, so a child the owner does not read blocks in its own write (back-pressure all the way up to the
    // decoder).  stderr is captured as usual.  Same ownership and threading as spawn().
    bool spawnStreaming(const std::vector<std::string>& argv, std::string& err);
    // Takes what the child's stdout holds now, up to `size` bytes, and never waits: 0 = nothing yet.  `eof` is set once the child has closed
    // its stdout and everything it wrote has been taken.  Only for a spawnStreaming() child; the owner's thread.
    size_t readOut(void* buf, size_t size, bool& eof);
    bool write(const void* data, size_t size);                              // false once the child closed its end, died, or was aborted
    // As above, and false also once `*cancel` is set (it is checked while the pipe is full), so the owner never has to abort() a child
    // that a stalled encoder keeps from taking its data.  `cancel` may be null.
    bool write(const void* data, size_t size, const std::atomic<bool>* cancel);
    void closeInput();                                                      // idempotent; write() afterwards returns false
    bool wait(int timeoutMs, int& exitCode);                                // true once exited (then exitCode is set); a negative timeout waits forever
    void kill();                                                            // kills and reaps
    void abort();                                                           // kills so a blocked write() returns false; reaped later by wait()/kill()/~Child.  Never race it with ~Child
    std::string stderrTail(size_t maxLines = 12) const;                     // the last lines of stderr (thread-safe against the reader)

private:
    bool spawnImpl(const std::vector<std::string>& argv, std::string& err, bool readStdout, bool streamStdout = false);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The child's last words, safe to show in a message: control characters (an ANSI escape from a codec library) become '?', each line is
// cut, and the whole is capped to `maxBytes` from the front so the end (the actual error) survives.  Shared by the recording backend and
// the export jobs.
std::string sanitizedStderrTail(const Child& c, size_t maxLines, size_t maxBytes);

// Executable lookup shared by the ffmpeg search and the package-manager detection.  On Windows the names are tried
// with .exe/.cmd/.bat appended.  Returns the full path, or "" when none of `dirs` holds an executable `name`.
std::string findExecutable(const std::string& name, const std::vector<std::string>& dirs);
// True if `path` names an existing regular file that can be executed (on Windows: that exists).
bool isExecutableFile(const std::string& path);
// The directories of the PATH environment variable, in order.
std::vector<std::string> pathDirs();
// An environment variable as UTF-8, "" when unset.  Windows: SDL's environment (the wide API converted); elsewhere the C library's,
// whose bytes are already what the app uses.
std::string envUtf8(const char* name);

}  // namespace vj::rec
