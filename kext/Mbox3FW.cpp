/* SPDX-FileCopyrightText: 2026 Mackie
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Mbox3FW: experimental kernel side of the Mbox 3 Pro driver (branch exp/kext).
 * Stage 0: a kext that only loads, logs and unloads. It has no IOKitPersonalities, so it never attaches to
 * anything by itself and is never loaded at boot; it is loaded by hand with kmutil for the load test.
 * The FireWire headers are included to check that the SDK still ships what the isochronous engine will use.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/firewire/IOFireWireController.h>
#include <IOKit/firewire/IOFWIsochChannel.h>
#include <IOKit/firewire/IOFWLocalIsochPort.h>
#include <IOKit/firewire/IOFWDCLPool.h>

class com_mbox3pro_Mbox3FW : public IOService {
    OSDeclareDefaultStructors(com_mbox3pro_Mbox3FW)
};
OSDefineMetaClassAndStructors(com_mbox3pro_Mbox3FW, IOService)

/* The kmod start/stop routines: log only. */
extern "C" kern_return_t Mbox3FW_start(kmod_info_t *, void *)
{
    IOLog("Mbox3FW: loaded (stage 0, does nothing)\n");
    return KERN_SUCCESS;
}
extern "C" kern_return_t Mbox3FW_stop(kmod_info_t *, void *)
{
    IOLog("Mbox3FW: unloaded\n");
    return KERN_SUCCESS;
}
