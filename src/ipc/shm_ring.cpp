// Shared-memory ring between app and driver: memfd region mapped twice back to back
// so messages that wrap stay contiguous. Also holds the positions and liveness counters.
