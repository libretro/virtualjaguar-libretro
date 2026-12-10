// Keeping the stream key out of every string that leaves the streaming code (#1275): logs, toasts, the failure detail in Settings, the
// argument dump and ffmpeg's stderr (ffmpeg prints the output URL, key included, on errors).  Pure: no I/O.
#pragma once

#include <string>
#include <vector>

namespace vj::rec {

extern const char* const kRedacted;   // "***"

// `text` with every secret removed.  Two passes:
//   1. each non-empty entry of `secrets` is replaced wherever it occurs, as it is or once the text is percent-decoded (so any mix of
//      escaped and plain bytes, either case of hex, '+' for a space), even inside another word: a leaked substring is worse than an
//      over-redacted sentence;
//   2. URLs are cleaned by their shape, so a key nobody registered is gone too: the password of user:pass@host (a lone token before the @
//      too), every path segment after the first of an rtmp / rtmps / rtmpt / rtmpe URL (rtmp://host/app/KEY -> rtmp://host/app/***),
//      the value of a query parameter named streamid, passphrase, key, token, secret, password, auth, sig ... (any URL), and the token
//      after "Bearer ".
std::string redactSecrets(const std::string& text, const std::vector<std::string>& secrets);

// Whether a URL query parameter of this name (any case) carries a secret.  The one list the redactor and the address check share.
bool sensitiveQueryName(const std::string& name);   // (the name is percent-decoded, repeatedly, and compared without case: %6Bey, k%65y and KEY are all "key")
// `s` with its %XX escapes decoded (and '+' as a space when `plus`); the one routine the validation, the key split and the redaction share.
std::string percentDecode(const std::string& s, bool plus = false);

// An argument list as one line for a log or a dump: each argument redacted, quoted when it holds a blank, and the value after
// -authorization (WHIP's bearer token) replaced whatever it is.
std::string redactArgv(const std::vector<std::string>& argv, const std::vector<std::string>& secrets);

}  // namespace vj::rec
