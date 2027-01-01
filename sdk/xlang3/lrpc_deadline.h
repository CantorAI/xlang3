/*
Copyright (C) 2026 CantorAI Inc. and The XLang Foundation
Licensed under the Apache License, Version 2.0
*/
#pragma once
#include "xlang3/abi/xapi.h"

#ifdef __cplusplus
extern "C" {
#endif
/* Deadline for outbound shared memory requests on this thread. A successful
   push must be paired with one pop on the same thread. Zero and nesting
   beyond 16 are rejected. A nested deadline can only shorten its parent.
   Calls fail fast if no request slots are free. This bounds transport waits,
   not local execution, and never establishes whether a remote effect ran. */
X3_API X3Status x3_lrpc_push_deadline(uint32_t timeout_ms);
X3_API void x3_lrpc_pop_deadline(void);
#ifdef __cplusplus
}
#include <stdexcept>
namespace X {
class LrpcDeadline final {
public:
  explicit LrpcDeadline(uint32_t timeout_ms) {
    if (x3_lrpc_push_deadline(timeout_ms) != X3_STATUS_OK)
      throw std::invalid_argument("invalid or overly nested LRPC deadline");
  }
  LrpcDeadline(const LrpcDeadline&) = delete;
  LrpcDeadline& operator=(const LrpcDeadline&) = delete;
  ~LrpcDeadline() { x3_lrpc_pop_deadline(); }
};
}
#endif
