#pragma once

#ifndef _WIN32

#include <sys/socket.h>

namespace tal::sealed {

[[nodiscard]] bool piped(int both[2], bool quiet);

[[nodiscard]] int socketed(int family, int type);

[[nodiscard]] int accepted(int one, sockaddr* told, socklen_t* much);

}

#endif
