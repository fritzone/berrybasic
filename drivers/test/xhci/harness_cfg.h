// Forced include for the harness build: the xHCI driver's clock comes from the
// ARM generic timer instead of the Pi's system timer.
#include <stdint.h>
uint32_t harness_now_us(void);
#define XHCI_NOW_US() harness_now_us()
#define XHCI_LOG_KBD_REPORTS 1   // the harness types nothing private
