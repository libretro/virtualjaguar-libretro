// The answers of the Export recordings window's file and folder dialogs (SDL calls back on any thread), kept apart from the window's
// openings: an answer carries the number of the opening that asked, and one from an earlier opening is dropped.
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace vj::rec {

class ExportMailbox {
public:
    // The window was opened (after it had been closed): earlier dialogs' answers no longer count, and what they left is cleared.
    void reopened()
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++epoch_;
        files_.clear();
        folderSet_ = false;
        folder_.clear();
    }
    // What a dialog asked now is handed as its user data.
    void* token() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return reinterpret_cast<void*>(static_cast<uintptr_t>(epoch_));
    }
    // The dialogs' callbacks (a null or empty list is a cancel).
    void filesPicked(void* token, const char* const* list)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!current(token)) return;
        for (; list && *list; ++list) files_.emplace_back(*list);
    }
    void folderPicked(void* token, const char* const* list)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!current(token)) return;
        folderSet_ = true;
        folder_ = list && list[0] ? list[0] : "";
    }
    // The window's frame takes what has come.
    void take(std::vector<std::string>& files, bool& folderSet, std::string& folder)
    {
        std::lock_guard<std::mutex> lk(mu_);
        files.swap(files_);
        folderSet = folderSet_;
        folderSet_ = false;
        folder = folder_;
    }

private:
    bool current(void* token) const { return static_cast<unsigned>(reinterpret_cast<uintptr_t>(token)) == epoch_; }
    mutable std::mutex mu_;
    unsigned epoch_ = 1;
    std::vector<std::string> files_;
    std::string folder_;
    bool folderSet_ = false;
};

}  // namespace vj::rec
