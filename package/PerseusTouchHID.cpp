// Pure UniXNU IOHIDDevice driver for Xiaomi Mi MIX 3 (perseus) touchscreen
// Matches 20H392 IOHIDDevice ABI (OriginalHidDeviceABI.h) and Apple IOHIDEventDriver.
// Follows UniXNU ShengHidInput pattern: combined Keyboard (1/6, ID 1) + Digitizer (0x0d/0x04, ID 2)
// descriptor + IOWorkLoop/IOCommandGate::runAction report submission.
#include "OriginalHidDeviceABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

struct PerseusTouchContact {
    bool active;
    uint8_t id;
    uint16_t x;
    uint16_t y;
};

class PerseusTouchHID : public IOHIDDevice {
    OSDeclareDefaultStructors(PerseusTouchHID)
    IOBufferMemoryDescriptor *mReportDesc;
    IOBufferMemoryDescriptor *mBtnDesc;
    IOWorkLoop *mWorkLoop;
    IOCommandGate *mCmdGate;
    uint32_t mLogW;
    uint32_t mLogH;
    PerseusTouchContact mPrev[5];
public:
    bool init(OSDictionary *properties = nullptr) override;
    void free() override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOWorkLoop *getWorkLoop() const override;
    OSString *newTransportString() const override;
    OSString *newProductString() const override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
    static IOReturn submitReportAction(OSObject *owner, void *arg0, void *arg1, void *, void *);
    static IOReturn submitButtonsAction(OSObject *owner, void *arg0, void *, void *, void *);
    IOReturn sendDigitizerReport(const PerseusTouchContact *contacts, uint32_t maxContacts);
    IOReturn sendButtonsReport(uint8_t mask);
    void publishContacts(const PerseusTouchContact *contacts, uint32_t maxContacts);
    void publishButtons(uint8_t mask);
};

OSDefineMetaClassAndStructors(PerseusTouchHID, IOHIDDevice)

static PerseusTouchHID *g_touch_hid = nullptr;
volatile int32_t g_perseus_hid_last_rc = 0;
volatile int32_t g_perseus_btn_last_rc = 0;

bool PerseusTouchHID::init(OSDictionary *properties) {
    mReportDesc = nullptr;
    mBtnDesc = nullptr;
    mWorkLoop = nullptr;
    mCmdGate = nullptr;
    mLogW = 1080;
    mLogH = 2340;
    memset(mPrev, 0, sizeof(mPrev));
    return IOHIDDevice::init(properties);
}

void PerseusTouchHID::free() {
    if (g_touch_hid == this) g_touch_hid = nullptr;
    if (mCmdGate && mWorkLoop) {
        mWorkLoop->removeEventSource(mCmdGate);
    }
    OSSafeReleaseNULL(mCmdGate);
    OSSafeReleaseNULL(mWorkLoop);
    OSSafeReleaseNULL(mReportDesc);
    OSSafeReleaseNULL(mBtnDesc);
    IOHIDDevice::free();
}

IOWorkLoop *PerseusTouchHID::getWorkLoop() const {
    return mWorkLoop ? mWorkLoop : IOHIDDevice::getWorkLoop();
}

bool PerseusTouchHID::start(IOService *provider) {
    unsigned lw = 0, lh = 0;
    if (PE_parse_boot_argn("offline-legacy-logical-w", &lw, sizeof(lw)) && lw >= 1080 && lw <= 16384 &&
        PE_parse_boot_argn("offline-legacy-logical-h", &lh, sizeof(lh)) && lh >= 2340 && lh <= 16384) {
        mLogW = lw;
        mLogH = lh;
    } else {
        mLogW = 1080;
        mLogH = 2340;
    }

    mWorkLoop = IOWorkLoop::workLoop();
    if (!mWorkLoop) return false;
    mCmdGate = IOCommandGate::commandGate(this);
    if (!mCmdGate || mWorkLoop->addEventSource(mCmdGate) != kIOReturnSuccess) {
        OSSafeReleaseNULL(mCmdGate);
        OSSafeReleaseNULL(mWorkLoop);
        return false;
    }

    mReportDesc = IOBufferMemoryDescriptor::withCapacity(32, kIODirectionOut);
    mBtnDesc = IOBufferMemoryDescriptor::withCapacity(2, kIODirectionOut);
    if (!mReportDesc || !mBtnDesc) {
        OSSafeReleaseNULL(mBtnDesc);
        OSSafeReleaseNULL(mReportDesc);
        mWorkLoop->removeEventSource(mCmdGate);
        OSSafeReleaseNULL(mCmdGate);
        OSSafeReleaseNULL(mWorkLoop);
        return false;
    }

    setProperty("Transport", "FIFO");
    setProperty("Product", "Perseus Touchscreen");
    setProperty("Manufacturer", "UniXNU");
    setProperty("Built-In", kOSBooleanTrue);
    setProperty("DisplayIntegrated", kOSBooleanTrue);
    setProperty("VendorID", (uint64_t)0x0483, 32);
    setProperty("ProductID", (uint64_t)0x5750, 32);
    // Keep PrimaryUsagePage/PrimaryUsage derived from Collection 1 (Keyboard 0x01/0x06) so
    // Apple's in-kernel IOHIDEventDriver matches cleanly; digitizerPairGuard promotes
    // the attached IOHIDEventDriver + IOHIDInterface to Digitizer (0x0d/0x04).
    setProperty("MaxInputReportSize", (uint64_t)32, 32);

    if (!IOHIDDevice::start(provider)) {
        mWorkLoop->removeEventSource(mCmdGate);
        OSSafeReleaseNULL(mCmdGate);
        OSSafeReleaseNULL(mWorkLoop);
        OSSafeReleaseNULL(mReportDesc);
        OSSafeReleaseNULL(mBtnDesc);
        return false;
    }
    g_touch_hid = this;
    IOLog("PerseusTouchHID: started (%ux%u combined Keyboard+Digitizer)\n", mLogW, mLogH);
    return true;
}

void PerseusTouchHID::stop(IOService *provider) {
    if (g_touch_hid == this) g_touch_hid = nullptr;
    IOHIDDevice::stop(provider);
}

OSString *PerseusTouchHID::newTransportString() const {
    return OSString::withCString("FIFO");
}

OSString *PerseusTouchHID::newProductString() const {
    return OSString::withCString("Perseus Touchscreen");
}

#define FINGER_DESC(xLo, xHi, yLo, yHi) \
    0x05, 0x0D,       /* Usage Page (Digitizers) */ \
    0x09, 0x22,       /* Usage (Finger) */ \
    0xA1, 0x02,       /* Collection (Logical) */ \
    0x09, 0x42,       /*   Usage (Tip Switch) */ \
    0x15, 0x00,       /*   Logical Minimum (0) */ \
    0x25, 0x01,       /*   Logical Maximum (1) */ \
    0x75, 0x01,       /*   Report Size (1) */ \
    0x95, 0x01,       /*   Report Count (1) */ \
    0x81, 0x02,       /*   Input (Data,Var,Abs) */ \
    0x09, 0x32,       /*   Usage (In Range) */ \
    0x81, 0x02,       /*   Input (Data,Var,Abs) */ \
    0x95, 0x06,       /*   Report Count (6) */ \
    0x81, 0x03,       /*   Input (Const,Var,Abs) */ \
    0x09, 0x51,       /*   Usage (Contact Identifier) */ \
    0x25, 0x7F,       /*   Logical Maximum (127) */ \
    0x75, 0x08,       /*   Report Size (8) */ \
    0x95, 0x01,       /*   Report Count (1) */ \
    0x81, 0x02,       /*   Input (Data,Var,Abs) */ \
    0x05, 0x01,       /*   Usage Page (Generic Desktop) */ \
    0x09, 0x30,       /*   Usage (X) */ \
    0x26, xLo, xHi,   /*   Logical Maximum (maxX) */ \
    0x75, 0x10,       /*   Report Size (16) */ \
    0x95, 0x01,       /*   Report Count (1) */ \
    0x81, 0x02,       /*   Input (Data,Var,Abs) */ \
    0x09, 0x31,       /*   Usage (Y) */ \
    0x26, yLo, yHi,   /*   Logical Maximum (maxY) */ \
    0x81, 0x02,       /*   Input (Data,Var,Abs) */ \
    0xC0              /* End Collection (Logical) */

IOReturn PerseusTouchHID::newReportDescriptor(IOMemoryDescriptor **descriptor) const {
    if (!descriptor) return kIOReturnBadArgument;
    const uint16_t maxX = (uint16_t)(mLogW > 0 ? mLogW - 1 : 1079);
    const uint16_t maxY = (uint16_t)(mLogH > 0 ? mLogH - 1 : 2339);
    const uint8_t xLo = (uint8_t)(maxX & 0xff), xHi = (uint8_t)((maxX >> 8) & 0xff);
    const uint8_t yLo = (uint8_t)(maxY & 0xff), yHi = (uint8_t)((maxY >> 8) & 0xff);

    const uint8_t desc[] = {
        // Collection 1 (Report ID 1): Standard Keyboard (0x01/0x06) for in-kernel IOHIDEventDriver matching
        0x05, 0x01,       // Usage Page (Generic Desktop)
        0x09, 0x06,       // Usage (Keyboard)
        0xA1, 0x01,       // Collection (Application)
        0x85, 0x01,       //   Report ID (1)
        0x05, 0x07,       //   Usage Page (Keyboard/Keypad)
        0x19, 0xE0,       //   Usage Minimum (Left Control)
        0x29, 0xE7,       //   Usage Maximum (Right GUI)
        0x15, 0x00,       //   Logical Minimum (0)
        0x25, 0x01,       //   Logical Maximum (1)
        0x75, 0x01,       //   Report Size (1)
        0x95, 0x08,       //   Report Count (8)
        0x81, 0x02,       //   Input (Data,Var,Abs)
        0x95, 0x01,       //   Report Count (1)
        0x75, 0x08,       //   Report Size (8)
        0x81, 0x03,       //   Input (Const,Var,Abs)
        0x95, 0x06,       //   Report Count (6)
        0x75, 0x08,       //   Report Size (8)
        0x15, 0x00,       //   Logical Minimum (0)
        0x25, 0x65,       //   Logical Maximum (101)
        0x19, 0x00,       //   Usage Minimum (0)
        0x29, 0x65,       //   Usage Maximum (101)
        0x81, 0x00,       //   Input (Data,Array)
        0xC0,             // End Collection (Keyboard)

        // Collection 2 (Report ID 2): Digitizer Touch Screen (0x0D/0x04)
        0x05, 0x0D,       // Usage Page (Digitizers)
        0x09, 0x04,       // Usage (Touch Screen)
        0xA1, 0x01,       // Collection (Application)
        0x85, 0x02,       //   Report ID (2)
        FINGER_DESC(xLo, xHi, yLo, yHi),
        FINGER_DESC(xLo, xHi, yLo, yHi),
        FINGER_DESC(xLo, xHi, yLo, yHi),
        FINGER_DESC(xLo, xHi, yLo, yHi),
        FINGER_DESC(xLo, xHi, yLo, yHi),
        0x05, 0x0D,       //   Usage Page (Digitizers)
        0x09, 0x54,       //   Usage (Contact Count)
        0x15, 0x00,       //   Logical Minimum (0)
        0x25, 0x05,       //   Logical Maximum (5)
        0x75, 0x08,       //   Report Size (8)
        0x95, 0x01,       //   Report Count (1)
        0x81, 0x02,       //   Input (Data,Var,Abs)
        0xC0,             // End Collection (Touch Screen)

        // Collection 3 (Report ID 3): Consumer Control Buttons (Power, Vol+, Vol-)
        0x05, 0x0C,       // Usage Page (Consumer)
        0x09, 0x01,       // Usage (Consumer Control)
        0xA1, 0x01,       // Collection (Application)
        0x85, 0x03,       //   Report ID (3)
        0x15, 0x00,       //   Logical Minimum (0)
        0x25, 0x01,       //   Logical Maximum (1)
        0x75, 0x01,       //   Report Size (1)
        0x95, 0x01,       //   Report Count (1)
        0x09, 0x30,       //   Usage (Power)
        0x81, 0x02,       //   Input (Data,Var,Abs)
        0x09, 0xE9,       //   Usage (Volume Increment)
        0x81, 0x02,       //   Input (Data,Var,Abs)
        0x09, 0xEA,       //   Usage (Volume Decrement)
        0x81, 0x02,       //   Input (Data,Var,Abs)
        0x95, 0x05,       //   Report Count (5)
        0x81, 0x03,       //   Input (Const,Var,Abs)
        0xC0              // End Collection (Consumer Control)
    };

    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(desc, sizeof(desc), kIODirectionOut);
    if (!buf) return kIOReturnNoMemory;
    *descriptor = buf;
    return kIOReturnSuccess;
}

IOReturn PerseusTouchHID::submitReportAction(OSObject *owner, void *arg0, void *arg1, void *, void *) {
    PerseusTouchHID *self = OSDynamicCast(PerseusTouchHID, owner);
    if (!self) return kIOReturnBadArgument;
    return self->sendDigitizerReport(reinterpret_cast<const PerseusTouchContact *>(arg0),
                                     (uint32_t)(uintptr_t)arg1);
}

IOReturn PerseusTouchHID::sendDigitizerReport(const PerseusTouchContact *contacts, uint32_t maxContacts) {
    if (!mReportDesc) return kIOReturnNotReady;
    uint8_t *pkt = reinterpret_cast<uint8_t *>(mReportDesc->getBytesNoCopy());
    if (!pkt) return kIOReturnNoMemory;
    memset(pkt, 0, 32);
    pkt[0] = 0x02; // Report ID 2 = Digitizer Touch Screen

    uint8_t count = 0;
    PerseusTouchContact nextPrev[5];
    memset(nextPrev, 0, sizeof(nextPrev));

    // Report active contacts first
    for (uint32_t i = 0; i < maxContacts && count < 5; i++) {
        if (!contacts[i].active) continue;
        uint8_t *slot = pkt + 1 + count * 6;
        slot[0] = 0x03; // TipSwitch | InRange
        slot[1] = contacts[i].id;
        slot[2] = (uint8_t)(contacts[i].x & 0xff);
        slot[3] = (uint8_t)((contacts[i].x >> 8) & 0xff);
        slot[4] = (uint8_t)(contacts[i].y & 0xff);
        slot[5] = (uint8_t)((contacts[i].y >> 8) & 0xff);
        nextPrev[count] = contacts[i];
        count++;
    }
    // Emit explicit TipSwitch=0, InRange=0 lift transition with original id & last (x, y)
    for (uint32_t p = 0; p < 5 && count < 5; p++) {
        if (!mPrev[p].active) continue;
        bool stillDown = false;
        for (uint32_t i = 0; i < maxContacts; i++) {
            if (contacts[i].active && contacts[i].id == mPrev[p].id) {
                stillDown = true;
                break;
            }
        }
        if (!stillDown) {
            uint8_t *slot = pkt + 1 + count * 6;
            slot[0] = 0x00; // TipSwitch=0, InRange=0
            slot[1] = mPrev[p].id;
            slot[2] = (uint8_t)(mPrev[p].x & 0xff);
            slot[3] = (uint8_t)((mPrev[p].x >> 8) & 0xff);
            slot[4] = (uint8_t)(mPrev[p].y & 0xff);
            slot[5] = (uint8_t)((mPrev[p].y >> 8) & 0xff);
            count++;
        }
    }
    memcpy(mPrev, nextPrev, sizeof(mPrev));
    pkt[31] = count;
    IOReturn rc = handleReport(mReportDesc, 0 /* kIOHIDReportTypeInput */, 0);
    g_perseus_hid_last_rc = (int32_t)rc;
    return rc;
}

void PerseusTouchHID::publishContacts(const PerseusTouchContact *contacts, uint32_t maxContacts) {
    if (mCmdGate) {
        mCmdGate->runAction(submitReportAction,
                            const_cast<PerseusTouchContact *>(contacts),
                            (void *)(uintptr_t)maxContacts);
    } else {
        sendDigitizerReport(contacts, maxContacts);
    }
}

IOReturn PerseusTouchHID::submitButtonsAction(OSObject *owner, void *arg0, void *, void *, void *) {
    PerseusTouchHID *self = OSDynamicCast(PerseusTouchHID, owner);
    if (!self) return kIOReturnBadArgument;
    return self->sendButtonsReport((uint8_t)(uintptr_t)arg0);
}

IOReturn PerseusTouchHID::sendButtonsReport(uint8_t mask) {
    if (!mBtnDesc) return kIOReturnNotReady;
    uint8_t *pkt = reinterpret_cast<uint8_t *>(mBtnDesc->getBytesNoCopy());
    if (!pkt) return kIOReturnNoMemory;
    pkt[0] = 0x03; // Report ID 3 = Consumer Control
    pkt[1] = mask & 0x07U;
    IOReturn rc = handleReport(mBtnDesc, 0 /* kIOHIDReportTypeInput */, 0);
    g_perseus_btn_last_rc = (int32_t)rc;
    return rc;
}

void PerseusTouchHID::publishButtons(uint8_t mask) {
    if (mCmdGate) {
        mCmdGate->runAction(submitButtonsAction, (void *)(uintptr_t)mask);
    } else {
        sendButtonsReport(mask);
    }
}

extern "C" {

IOService *perseus_touch_hid_allocate(void) {
    return new PerseusTouchHID;
}

void perseus_hid_report_touch(const void *contacts, uint32_t max_contacts) {
    PerseusTouchHID *dev = g_touch_hid;
    if (dev) {
        dev->publishContacts(reinterpret_cast<const PerseusTouchContact *>(contacts), max_contacts);
    }
}

int perseus_hid_is_ready(void) {
    return g_touch_hid != nullptr ? 1 : 0;
}

void perseus_hid_report_buttons(uint8_t mask) {
    PerseusTouchHID *dev = g_touch_hid;
    if (dev) {
        dev->publishButtons(mask);
    }
}

} // extern "C"
