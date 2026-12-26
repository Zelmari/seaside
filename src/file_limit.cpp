#include "file_limit.hpp"

#include <cstdio>
#include <optional>

namespace seaside {
namespace {

// Set once at startup, before anything else runs.
std::optional<rlim_t> usual_limit;

} // namespace

void raise_file_limit() noexcept {
    rlimit limit{};
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur == limit.rlim_max) {
        return;
    }
    const auto usual = limit.rlim_cur;
    limit.rlim_cur = limit.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &limit) != 0) {
        std::perror("seaside: could not raise the limit for open files");
        return;
    }
    usual_limit = usual;
}

UsualFileLimit::UsualFileLimit() noexcept {
    if (usual_limit && getrlimit(RLIMIT_NOFILE, &raised_) == 0) {
        rlimit usual = raised_;
        usual.rlim_cur = *usual_limit;
        lowered_ = setrlimit(RLIMIT_NOFILE, &usual) == 0;
    }
}

UsualFileLimit::~UsualFileLimit() noexcept {
    if (lowered_) {
        (void)setrlimit(RLIMIT_NOFILE, &raised_);
    }
}

} // namespace seaside
