#pragma once

#include "heartbeat/http.hpp"
#include "heartbeat/monitor.hpp"

namespace heartbeat {

// Maps the small HTTP JSON API onto a Monitor.
class Api {
 public:
  explicit Api(Monitor& monitor) : monitor_(monitor) {}
  http::Response handle(const http::Request& request);

 private:
  Monitor& monitor_;
};

}  // namespace heartbeat
