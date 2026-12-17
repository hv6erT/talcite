#pragma once

#include <memory>

#include "tal/crypto.hpp"
#include "tal/peer.hpp"

namespace tal::testing {

void talk(net::Handshake& calling, net::Handshake& answering);

void agree(const std::shared_ptr<crypto::Cipher>& cipher);

}
