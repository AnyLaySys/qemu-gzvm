#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/display/ramfb.h"

const VMStateDescription ramfb_vmstate = {};

bool ramfb_active(const RAMFBState *s)
{
    return false;
}

void ramfb_disable(RAMFBState *s)
{
}

void ramfb_display_update(QemuConsole *con, RAMFBState *s)
{
}

RAMFBState *ramfb_setup(bool romfile, Error **errp)
{
    error_setg(errp, "ramfb support not available");
    return NULL;
}
