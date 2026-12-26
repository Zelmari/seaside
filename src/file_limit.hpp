#ifndef SEASIDE_FILE_LIMIT_HPP
#define SEASIDE_FILE_LIMIT_HPP

#include <sys/resource.h>

namespace seaside {

// Lets Seaside open as many files as the system allows. Each buffer of an app
// takes one, so a single app could otherwise soon use up the usual 1024.
void raise_file_limit() noexcept;

// Programs started while this exists get the limit that Seaside was started
// with. Some can't handle more.
class UsualFileLimit final {
  public:
    UsualFileLimit() noexcept;
    ~UsualFileLimit() noexcept;
    UsualFileLimit(const UsualFileLimit &) = delete;
    UsualFileLimit &operator=(const UsualFileLimit &) = delete;

  private:
    rlimit raised_{};
    bool lowered_ = false;
};

} // namespace seaside
#endif
