// Publisher API: try_claim() reserves space in the shared-memory ring, commit() publishes it.
// No syscalls, no allocation, no exceptions on the hot path.

#pragma once
