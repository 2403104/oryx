// Kernel bypass: talks to the network card directly through DPDK.
// Polls the card's receive queue, so there are no interrupts and no system calls.

#pragma once
