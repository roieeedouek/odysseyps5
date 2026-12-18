// What the rest of the runtime asks the socket service (runtime/services/bsd.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// True while none of the guest's sockets is connected (or connecting). *connects counts the connections ever made: the
// same number at two times without a connection means there was none in between.
bool bsd_offline(uint64_t *connects);
