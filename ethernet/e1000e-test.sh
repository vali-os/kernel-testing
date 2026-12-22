#!/usr/bin/env bash
# Host tests for the e1000e Ethernet driver (modules/eth/e1000e). Runs
# e1000e_test.c, e1000e_rings_test.c and e1000e_interrupt_test.c, which build the
# whole driver and the common MDIO and PHY code against the model of the card in
# e1000e_model.c. Also checks the builds that limit the interrupt modes, the
# diagnostic build, and the object code of the fast interrupt handler. With
# --mutation-check, every listed change to the driver must make a test fail a
# check.
set -euo pipefail
if [[ $# -gt 1 || ( $# == 1 && ${1:-} != --mutation-check ) ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-e1000e-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
for protocol in contracts/netadapter contracts/driver device file process contracts/filesystem contracts/usbhost; do
    python3 "$root/librt/libgracht/generator/parser.py" --service "$root/protocols/$protocol.gr" \
        --out "$temporary" --lang-c --client --server >/dev/null
done
flags=(-std=c11 -fms-extensions -DVALI -DMOLLENOS -D_POSIX_C_SOURCE=200809L
       '-DSERVICEAPI=static inline' -DSERVICEABI= -Wall -Wextra -Werror
       -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare -Wno-ignored-attributes
       -ffunction-sections -fdata-sections -fsanitize=address,undefined -g)
for include in testing/ethernet/include testing/netadapter/include testing/include librt/libos/include \
               librt/libgracht/include librt/libddk/include librt/libds/include librt/libusb/include; do
    flags+=(-I "$root/$include")
done
flags+=(-isystem "$temporary" -idirafter "$root/librt/libc/include")

# Builds the test against the modules under $1. The other arguments are further
# compiler flags. The output goes to $temporary/output.
build() {
    local tree=$1
    local eth=$1/modules/eth
    local driver=$eth/e1000e
    shift

    rm -f "$temporary/e1000e"
    clang "${flags[@]}" "$@" "$tree/testing/ethernet/e1000e_test.c" "$tree/testing/ethernet/e1000e_rings_test.c" \
        "$tree/testing/ethernet/e1000e_interrupt_test.c" "$tree/testing/ethernet/e1000e_model.c" \
        "$driver/controller.c" "$driver/diagnostics.c" "$driver/family.c" "$driver/family-82574.c" \
        "$driver/interrupt.c" "$driver/link.c" "$driver/mac.c" "$driver/main.c" "$driver/mdio.c" \
        "$driver/process.c" "$driver/queues.c" "$driver/transfer.c" \
        "$eth/common/mdio.c" "$eth/common/phy.c" "$eth/common/phy-broadcom.c" "$root/librt/libds/list.c" \
        -Wl,--gc-sections -Wl,--wrap=calloc -Wl,--wrap=ioctl -Wl,--wrap=read -Wl,--wrap=close \
        -o "$temporary/e1000e" > "$temporary/output" 2>&1
}

# Builds and runs the test. Returns 1 when the build fails, or the exit code of
# the test, with the output in $temporary/output.
build_and_run() {
    build "$1" || return 1
    timeout 60 "$temporary/e1000e" "$1/modules/eth/e1000e/e1000e.yaml" >> "$temporary/output" 2>&1
}

if ! build_and_run "$root"; then
    cat "$temporary/output"
    exit 1
fi
cat "$temporary/output"

# The test images that ask for INTx only, or that only poll, and a diagnostic
# image. Each picks the interrupt its build names.
for option in E1000E_INTERRUPT_MODES=0x1 E1000E_INTERRUPT_MODES=0x0 VALI_ETHERNET_DIAGNOSTICS=1; do
    if ! build "$root" "-D$option" || ! timeout 60 "$temporary/e1000e" modes >> "$temporary/output" 2>&1; then
        cat "$temporary/output"
        exit 1
    fi
    echo "$option: $(cat "$temporary/output")"
done

# The kernel maps one page from the entry of the fast handler and nothing else of
# the module. The handler must be shorter than a page, reach no global (it has no
# relocation) and call nothing but its function table (no direct call).
check_fast_handler() {
    local compiler=${VALI_CLANG:-/usr/local/valicc/bin/clang}
    local object="$temporary/interrupt.o"
    local architecture symbol body size target

    if [[ ! -x $compiler ]] || ! command -v llvm-objdump >/dev/null; then
        echo "The Vali compiler or llvm-objdump is missing, the fast handler check is skipped"
        return 0
    fi
    for architecture in i386 amd64 aarch64; do
        target=(--target=$architecture-uml-vali -std=gnu11 -fms-extensions -ffreestanding -nostdlibinc -O3
                -Wall -Wextra -Werror -Wno-address-of-packed-member -Wno-unused-parameter -ffunction-sections
                -isystem "$temporary")
        symbol=E1000eFastInterrupt
        if [[ $architecture == aarch64 ]]; then
            target+=(-march=armv8-a -mno-outline-atomics)
        elif [[ $architecture == i386 ]]; then
            # COFF puts an underscore in front of C symbols on i386.
            symbol=_E1000eFastInterrupt
        fi
        for include in libc libos libddk libds libgracht; do
            target+=(-I "$root/librt/$include/include")
        done
        "$compiler" "${target[@]}" -c "$1/interrupt.c" -o "$object"
        body=$(llvm-objdump -d -r --disassemble-symbols="$symbol" "$object" | sed "1,/<$symbol>:/d")
        size=$(printf '%s\n' "$body" | grep -cE '^ *[0-9a-f]+:.*[0-9a-f]{2}' || true)
        if [[ $size -lt 10 ]]; then
            echo "The fast handler was not found on $architecture" >&2
            return 1
        fi
        # An instruction takes at most 15 bytes.
        if [[ $((size * 15)) -ge 4096 ]]; then
            echo "The fast handler may be longer than a page on $architecture" >&2
            return 1
        fi
        if grep -qE 'IMAGE_REL|R_[A-Z0-9]+_' <<< "$body" ||
           grep -qE '[[:space:]](bl|call|calll|callq)[[:space:]]+(0x)?[0-9a-f]+ <' <<< "$body"; then
            echo "The fast handler reaches outside its page on $architecture:" >&2
            printf '%s\n' "$body" >&2
            return 1
        fi
        echo "Fast handler on $architecture: $size instructions, no relocation, no direct call"
    done
}
check_fast_handler "$root/modules/eth/e1000e"

if [[ "${1:-}" != "--mutation-check" ]]; then
    exit 0
fi

# Each mutation is: name, the file under modules/eth/e1000e, the exact text in
# that file, its replacement.
mutations=(
    "vendor not checked"
    "family.c"
    "    if (vendorId != E1000E_VENDOR_INTEL) {"
    "    if (0) {"
    "one ID missing in the table"
    "family.c"
    "    { 0x10F6, &g_e1000eFamily82574 }, // 82574L (82574LA in Linux)
"
    ""
    "wrong ID in the table"
    "family.c"
    "{ 0x150C,"
    "{ 0x150D,"
    "one ID missing in the manifest"
    "e1000e.yaml"
    "      - 0x10f6
"
    ""
    "extra ID in the manifest"
    "e1000e.yaml"
    "      - 0x150c
"
    "      - 0x150c
      - 0x153a
"
    "wrong RAL0 offset"
    "registers.h"
    "E1000E_RAL0       0x5400U"
    "E1000E_RAL0       0x5408U"
    "wrong AUTO_RD bit"
    "registers.h"
    "E1000E_EECD_AUTO_RD (1U << 9)"
    "E1000E_EECD_AUTO_RD (1U << 8)"
    "wrong GCR2 offset"
    "registers.h"
    "0x5B64U"
    "0x5B60U"
    "capability bit of the status not checked"
    "family-82574.c"
    "    if (!(value & PCI_CONFIG_STATUS_CAPABILITIES)) {"
    "    if (0) {"
    "wrong capability taken"
    "family-82574.c"
    "#define PCI_CAPABILITY_ID_PCI_EXPRESS  0x10U"
    "#define PCI_CAPABILITY_ID_PCI_EXPRESS  0x05U"
    "capability walk not bounded at 48"
    "family-82574.c"
    "#define PCI_CAPABILITY_MAX_COUNT       48U"
    "#define PCI_CAPABILITY_MAX_COUNT       4800U"
    "only L1 turned off"
    "family-82574.c"
    "#define PCI_EXPRESS_LINK_CONTROL_ASPM (PCI_EXPRESS_LINK_CONTROL_L0S | PCI_EXPRESS_LINK_CONTROL_L1)"
    "#define PCI_EXPRESS_LINK_CONTROL_ASPM (PCI_EXPRESS_LINK_CONTROL_L1)"
    "whole Link Control cleared"
    "family-82574.c"
    "    value = before & ~PCI_EXPRESS_LINK_CONTROL_ASPM;"
    "    value = 0;"
    "Link Control written when ASPM is off"
    "family-82574.c"
    "    if (!(before & PCI_EXPRESS_LINK_CONTROL_ASPM)) {"
    "    if (0) {"
    "ASPM still on not noticed"
    "family-82574.c"
    "    if (after & PCI_EXPRESS_LINK_CONTROL_ASPM) {"
    "    if (0) {"
    "failed ASPM write ignored"
    "family-82574.c"
    "    if (status != OS_EOK) {
        WARNING(\"e1000e %u: turning ASPM off failed: %u\", deviceId, status);"
    "    if (0) {
        WARNING(\"e1000e %u: turning ASPM off failed: %u\", deviceId, status);"
    "failed ASPM check ignored"
    "family-82574.c"
    "    if (status != OS_EOK) {
        WARNING(\"e1000e %u: checking"
    "    after = 0;
    if (0) {
        WARNING(\"e1000e %u: checking"
    "PHY flag not read back"
    "family-82574.c"
    "        if (value & E1000E_EXTCNF_CTRL_SWFLAG) {"
    "        if (1 || value) {"
    "one PHY flag try less"
    "family-82574.c"
    "#define E1000E_82574_PHY_FLAG_TRIES   10U"
    "#define E1000E_82574_PHY_FLAG_TRIES   9U"
    "refused PHY flag not reported"
    "family-82574.c"
    "    return OS_ETIMEOUT;
}

// Waits until the card has loaded"
    "    return OS_EOK;
}

// Waits until the card has loaded"
    "PHY flag not given back"
    "family-82574.c"
    "    return E1000eMacModify(controller, E1000E_EXTCNF_CTRL, E1000E_EXTCNF_CTRL_SWFLAG, 0);"
    "    return OS_EOK;"
    "settings not waited for"
    "family-82574.c"
    "        if (value & E1000E_EECD_AUTO_RD) {"
    "        if (1 || value) {"
    "settings waited for too long"
    "family-82574.c"
    "#define E1000E_82574_AUTO_READ_TIMEOUT_US 20000U"
    "#define E1000E_82574_AUTO_READ_TIMEOUT_US 40000U"
    "no wait for the PHY settings"
    "family-82574.c"
    "    return E1000eWaitUs(E1000E_82574_PHY_SETTINGS_WAIT_US);"
    "    return OS_EOK;"
    "reset without the PHY flag"
    "family-82574.c"
    "    lockStatus = controller->Family->LockPhy(controller);"
    "    lockStatus = OS_ETIMEOUT;"
    "refused PHY flag stops the reset"
    "family-82574.c"
    "resetting without the PHY access flag (%u)\", controller->Device->Base.Id, lockStatus);"
    "resetting without the PHY access flag (%u)\", controller->Device->Base.Id, lockStatus);
        return lockStatus;"
    "PHY flag kept after the reset"
    "family-82574.c"
    "    if (lockStatus == OS_EOK) {
        unlockStatus"
    "    if (0) {
        unlockStatus"
    "failed unlock after the reset ignored"
    "family-82574.c"
    "        if (unlockStatus != OS_EOK && status == OS_EOK) {"
    "        if (0) {"
    "reset bit not written"
    "family-82574.c"
    "    status = E1000eMacModify(controller, E1000E_CTRL, 0, E1000E_CTRL_RST);"
    "    status = OS_EOK;"
    "TXDCTL fix missing"
    "family-82574.c"
    "    { E1000E_TXDCTL,   E1000E_TXDCTL_WTHRESH_MASK, E1000E_TXDCTL_ONE_BY_ONE | E1000E_TXDCTL_COUNT_DESC },
"
    ""
    "TARC0 bits 30:27 kept"
    "family-82574.c"
    "E1000E_TARC0_BITS_30_27,    E1000E_TARC0_BIT26"
    "0, E1000E_TARC0_BIT26"
    "TARC0 bit 26 not set"
    "family-82574.c"
    "E1000E_TARC0_BITS_30_27,    E1000E_TARC0_BIT26"
    "E1000E_TARC0_BITS_30_27, 0"
    "CTRL bit 29 kept"
    "family-82574.c"
    "    { E1000E_CTRL,     E1000E_CTRL_BIT29,          0 },
"
    ""
    "CTRL_EXT bits swapped"
    "family-82574.c"
    "E1000E_CTRL_EXT_BIT23,      E1000E_CTRL_EXT_BIT22"
    "E1000E_CTRL_EXT_BIT22,   E1000E_CTRL_EXT_BIT23"
    "GCR L1 bit missing"
    "family-82574.c"
    "E1000E_GCR_BIT22 | E1000E_GCR_L1_WITHOUT_L0S"
    "E1000E_GCR_BIT22"
    "GCR bit 22 missing"
    "family-82574.c"
    "E1000E_GCR_BIT22 | E1000E_GCR_L1_WITHOUT_L0S"
    "E1000E_GCR_L1_WITHOUT_L0S"
    "GCR2 fix missing"
    "family-82574.c"
    "                       E1000E_GCR2_BIT0 }"
    "                       0 }"
    "failed fix ignored"
    "family-82574.c"
    "g_fixes[i].Set);
        if (status != OS_EOK) {"
    "g_fixes[i].Set);
        if (0) {"
    "short waits sleep"
    "mac.c"
    "    if (microseconds >= E1000E_SHORTEST_SLEEP_US) {"
    "    if (1) {"
    "no busy-wait when the job cannot sleep"
    "mac.c"
    "    status = DDKStallUs(microseconds);"
    "    status = OS_EOK;"
    "modify drops the other bits"
    "mac.c"
    "    return E1000eMacWrite(controller, offset, (value & ~clear) | set);"
    "    (void)value;
    return E1000eMacWrite(controller, offset, set);"
    "card that does not answer accepted"
    "mac.c"
    "    if (value == E1000E_ALL_BITS) {"
    "    if (0) {"
    "card not marked as identified"
    "mac.c"
    "    controller->Hardware = E1000E_HARDWARE_IDENTIFIED;
    return OS_EOK;"
    "    return OS_EOK;"
    "DMA not stopped before the reset"
    "mac.c"
    "    status = E1000eMacModify(controller, E1000E_CTRL, 0, E1000E_CTRL_MASTER_DISABLE);"
    "    status = OS_EOK;"
    "open DMA requests not waited for"
    "mac.c"
    "        if (!(value & E1000E_STATUS_MASTER_ENABLE)) {"
    "        if (1 || value) {"
    "open DMA requests stop the reset"
    "mac.c"
    "STATUS=0x%08x, resetting anyway\",
                controller->Device->Base.Id, waited, value);
            return OS_EOK;"
    "STATUS=0x%08x, resetting anyway\",
                controller->Device->Base.Id, waited, value);
            return OS_ETIMEOUT;"
    "reset bit not checked"
    "mac.c"
    "    if ((control & E1000E_CTRL_RST) || "
    "    if ("
    "receiver not checked"
    "mac.c"
    "(receive & E1000E_RCTL_EN) || (transmit"
    "(transmit"
    "transmitter not checked"
    "mac.c"
    " || (transmit & E1000E_TCTL_EN)) {"
    ") {"
    "interrupts on during the reset"
    "mac.c"
    "    // as a reset in the middle of a PCIe request can block the bus.
    status = E1000eMacWrite(controller, E1000E_IMC, E1000E_ALL_BITS);"
    "    // as a reset in the middle of a PCIe request can block the bus.
    status = OS_EOK;"
    "receiver on during the reset"
    "mac.c"
    "    status = E1000eMacModify(controller, E1000E_RCTL, E1000E_RCTL_EN, 0);"
    "    status = OS_EOK;"
    "transmitter on during the reset"
    "mac.c"
    "    status = E1000eMacModify(controller, E1000E_TCTL, E1000E_TCTL_EN, 0);"
    "    status = OS_EOK;"
    "frames in flight not waited for"
    "mac.c"
    "    status = E1000eWaitUs(E1000E_ENGINE_STOP_WAIT_US);"
    "    status = OS_EOK;"
    "failed chip reset ignored"
    "mac.c"
    "    status = controller->Family->ResetChip(controller);
    if (status != OS_EOK) {"
    "    status = controller->Family->ResetChip(controller);
    if (0) {"
    "interrupts not disabled after the reset"
    "mac.c"
    "    // The reset can leave causes behind. Reading ICR clears them.
    status = E1000eMacWrite(controller, E1000E_IMC, E1000E_ALL_BITS);"
    "    // The reset can leave causes behind. Reading ICR clears them.
    status = OS_EOK;"
    "causes left after the reset"
    "mac.c"
    "    (void)E1000eRegisterRead(&controller->Registers, E1000E_ICR);
"
    ""
    "address bytes in the wrong order"
    "mac.c"
    "(uint8_t)high, (uint8_t)(high >> 8)"
    "(uint8_t)(high >> 8), (uint8_t)high"
    "group address accepted"
    "mac.c"
    "    if ((mac[0] & 1) || !("
    "    if (!("
    "zero address accepted"
    "mac.c"
    "!(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5])"
    "0"
    "last address byte ignored"
    "mac.c"
    "mac[3] | mac[4] | mac[5])) {"
    "mac[3] | mac[4])) {"
    "SLU not set"
    "mac.c"
    "        E1000E_CTRL_SLU);"
    "        0);"
    "forced speed kept"
    "mac.c"
    "        E1000E_CTRL_FRCSPD | E1000E_CTRL_FRCDPX"
    "        E1000E_CTRL_FRCDPX"
    "pause frames kept"
    "mac.c"
    " | E1000E_CTRL_RFCE | E1000E_CTRL_TFCE,"
    ","
    "transaction not waited for"
    "mdio.c"
    "        if (value & E1000E_MDIC_READY) {"
    "        if (1 || value) {"
    "transaction wait not bounded at 100 ms"
    "mdio.c"
    "#define E1000E_MDIO_TIMEOUT_US      100000U"
    "#define E1000E_MDIO_TIMEOUT_US      200000U"
    "MDIC error bit ignored"
    "mdio.c"
    "    if (value & E1000E_MDIC_ERROR) {"
    "    if (0) {"
    "answer of another register accepted"
    "mdio.c"
    "    if ((value ^ command) & E1000E_MDIC_REGISTER_MASK) {"
    "    if (0) {"
    "PHY not reserved"
    "mdio.c"
    "    status = controller->Family->LockPhy(controller);"
    "    status = OS_EOK;"
    "PHY kept after a transaction"
    "mdio.c"
    "    unlockStatus = controller->Family->UnlockPhy(controller);"
    "    unlockStatus = OS_EOK;"
    "failed transaction ignored"
    "mdio.c"
    "    if (status != OS_EOK) {
        return status;
    }
    return unlockStatus;"
    "    return unlockStatus;"
    "failed unlock ignored"
    "mdio.c"
    "    return unlockStatus;"
    "    (void)unlockStatus;
    return OS_EOK;"
    "write sent as a read"
    "mdio.c"
    "__Command(E1000E_MDIC_WRITE, address, reg) | value"
    "__Command(E1000E_MDIC_READ, address, reg) | value"
    "card that is gone reported as a link"
    "link.c"
    "    if (value == E1000E_ALL_BITS) {"
    "    if (0) {"
    "speed read while the link is down"
    "link.c"
    "    if (!(value & E1000E_STATUS_LU)) {"
    "    if (0) {"
    "speeds swapped"
    "link.c"
    "        link->Speed = 100;"
    "        link->Speed = 10;"
    "duplex inverted"
    "link.c"
    "(value & E1000E_STATUS_FD) != 0"
    "(value & E1000E_STATUS_FD) == 0"
    "lost card logged on every read"
    "link.c"
    "        if (previous != E1000E_LINK_LOST) {"
    "        if (1) {"
    "lost card not remembered"
    "link.c"
    "        state->State = E1000E_LINK_LOST;
"
    ""
    "unchanged link reported again"
    "link.c"
    "    } else if (previous == E1000E_LINK_KNOWN && !memcmp(link, &state->Current, sizeof(*link))) {"
    "    } else if (0) {"
    "first link not reported when it is down"
    "link.c"
    "previous == E1000E_LINK_KNOWN && "
    "previous != E1000E_LINK_LOST && "
    "failed family step ignored"
    "link.c"
    "    if (status != OS_EOK) {
        ERROR(\"e1000e %u: handling the link change"
    "    if (0) {
        ERROR(\"e1000e %u: handling the link change"
    "failed family step not repeated"
    "link.c"
    "    state->State = E1000E_LINK_UNREAD;
    status = controller"
    "    state->Current = *link;
    state->State = E1000E_LINK_KNOWN;
    status = controller"
    "lost card read every second"
    "link.c"
    "    return controller->Link.State == E1000E_LINK_LOST ?"
    "    return controller->Link.State == E1000E_LINK_LOST && 0 ?"
    "retry wait does not grow"
    "process.c"
    "        waitMs *= 2;"
    "        waitMs *= 1;"
    "retry wait not limited"
    "process.c"
    "    return waitMs < E1000E_TEARDOWN_RETRY_MAX_INTERVAL_MS ? waitMs : E1000E_TEARDOWN_RETRY_MAX_INTERVAL_MS;"
    "    return waitMs;"
    "teardown retried on every pass"
    "process.c"
    "        if (now >= controller->Teardown.NextAttempt) {"
    "        if (1) {"
    "link read on every pass"
    "process.c"
    "    if ((causes & E1000E_ICR_LSC) || now >= controller->Link.NextPoll) {"
    "    if (1) {
        g_e1000eMdioOperations.DelayUs(NULL, 1000);
        controller->Link.State = E1000E_LINK_UNREAD;"
    "link never read again"
    "process.c"
    "now + E1000eLinkPollInterval(controller)"
    "UINT64_MAX"
    "BAR0 looked up by position"
    "controller.c"
    "        if (resources.Registers[i].Id == bar0->Id) {"
    "        if (bar0 != NULL) {"
    "port window accepted"
    "controller.c"
    "    if (controller->Registers.Type != DeviceIoMemoryBased ||
        "
    "    if ("
    "small window accepted"
    "controller.c"
    " ||
        controller->Registers.Access.Memory.Length < E1000E_REGISTER_WINDOW_SIZE) {"
    ") {"
    "ASPM left on"
    "controller.c"
    "    controller->Family->DisableLinkPowerSaving(controller);
"
    ""
    "card not reset at the start"
    "controller.c"
    "    status = E1000eMacReset(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000eMacReadAddress"
    "    status = E1000eMacReadAddress"
    "chip fixes left out"
    "mac.c"
    "    status = controller->Family->ApplyFixes(controller);"
    "    status = OS_EOK;"
    "100 Mbit/s limit given to the PHY"
    "controller.c"
    "        .MaxSpeed = 0"
    "        .MaxSpeed = 100"
    "MII mode given to the PHY"
    "controller.c"
    "EthernetPhyModeGmii"
    "EthernetPhyModeMii"
    "failed PHY setup ignored"
    "controller.c"
    "setting up the PHY at address %u failed: %u\", deviceId, family->PhyAddress, status);
        return status;"
    "setting up the PHY at address %u failed: %u\", deviceId, family->PhyAddress, status);"
    "other PHY not logged"
    "controller.c"
    "    if (controller->Phy.Id != family->PhyId) {"
    "    if (0) {"
    "MAC not set up at creation"
    "controller.c"
    "    return E1000eMacSetup(controller);"
    "    return OS_EOK;"
    "second creation accepted"
    "controller.c"
    "    if (controller->State != E1000E_STATE_NEW) {"
    "    if (0) {"
    "device not stopped after a failed mapping"
    "controller.c"
    "    if (controller->State == E1000E_STATE_PREPARED) {
        status = __StopDevice(controller);"
    "    if (controller->State == E1000E_STATE_PREPARED) {
        status = OS_EOK;"
    "card not reset at teardown"
    "controller.c"
    "    status = EthernetQueuesReset(&controller->Adapter);"
    "    status = OS_EOK;"
    "card that never answered is written"
    "controller.c"
    "    if (controller->Hardware != E1000E_HARDWARE_UNKNOWN) {"
    "    if (1) {"
    "failed device stop ignored"
    "controller.c"
    "    if (controller->State == E1000E_STATE_STOPPED) {
        status = __ReleaseResources(controller);
        if (status != OS_EOK) {"
    "    if (controller->State == E1000E_STATE_STOPPED) {
        status = __ReleaseResources(controller);
        if (0) {"
    "mapping not released"
    "controller.c"
    "        status = DeviceIoRelease(&controller->Registers);"
    "        status = OS_EOK;"
    "other bus types accepted"
    "main.c"
    "    if (device->Type != BusTypePci) {"
    "    if (0) {"
    "device registered twice"
    "main.c"
    "    if (list_find(&g_controllers, (void*)(uintptr_t)device->Base.Id) != NULL) {"
    "    if (0) {"
    "only the first card is polled"
    "main.c"
    "        wanted = E1000eControllerProcess(controller);"
    "        wanted = interval;
        if (controller == g_controllers.head->value) {
            wanted = E1000eControllerProcess(controller);
        }"
    "destroyed card stays listed"
    "main.c"
    "        if (controller->State == E1000E_STATE_DESTROYED) {"
    "        if (0) {"
    "failed creation not cleaned up"
    "main.c"
    "        status = E1000eControllerShutdown(controller);"
    "        status = OS_EBUSY;"
    "unload stops at the first failing card"
    "main.c"
    "            result = status;
            continue;"
    "            return status;"
    "unload gives up"
    "main.c"
    "        if (status == OS_EOK) {
            break;"
    "        if (status == OS_EOK || attempts == 3) {
            break;"
    "worker spins without a wait"
    "main.c"
    "        if (status != OS_EOK) {
            ERROR(\"e1000e: the poll worker"
    "        if (0) {
            ERROR(\"e1000e: the poll worker"
    "wrong driver-loaded bit"
    "registers.h"
    "E1000E_CTRL_EXT_DRV_LOAD (1U << 28)"
    "E1000E_CTRL_EXT_DRV_LOAD (1U << 27)"
    "wrong RXO bit"
    "registers.h"
    "E1000E_ICR_RXO          (1U << 6)"
    "E1000E_ICR_RXO          (1U << 5)"
    "wrong BAM bit"
    "registers.h"
    "E1000E_RCTL_BAM   (1U << 15)"
    "E1000E_RCTL_BAM   (1U << 5)"
    "wrong RDT offset"
    "registers.h"
    "E1000E_RDT   0x2818U"
    "E1000E_RDT   0x2810U"
    "wrong TDH offset"
    "registers.h"
    "E1000E_TDH   0x3810U"
    "E1000E_TDH   0x3818U"
    "carrier extension error accepted"
    "registers.h"
    "E1000E_RX_FRAME_ERRORS 0x97U"
    "E1000E_RX_FRAME_ERRORS 0x87U"
    "checksum error drops the frame"
    "registers.h"
    "E1000E_RX_FRAME_ERRORS 0x97U"
    "E1000E_RX_FRAME_ERRORS 0xFFU"
    "no CRC asked for"
    "registers.h"
    "E1000E_TX_IFCS (1U << 25)"
    "E1000E_TX_IFCS 0U"
    "write-back threshold kept"
    "family-82574.c"
    "{ E1000E_TXDCTL,   E1000E_TXDCTL_WTHRESH_MASK,"
    "{ E1000E_TXDCTL,   0,"
    "write-back policy not set"
    "family-82574.c"
    "{ E1000E_TXDCTL,   E1000E_TXDCTL_WTHRESH_MASK, E1000E_TXDCTL_ONE_BY_ONE | "
    "{ E1000E_TXDCTL,   E1000E_TXDCTL_WTHRESH_MASK, "
    "TXDCTL of queue 1 left out"
    "family-82574.c"
    "    { E1000E_TXDCTL1,  E1000E_TXDCTL_WTHRESH_MASK, E1000E_TXDCTL_ONE_BY_ONE | E1000E_TXDCTL_COUNT_DESC },
"
    ""
    "driver-loaded bit not set"
    "family-82574.c"
    "    return E1000eMacModify(controller, E1000E_CTRL_EXT, 0, E1000E_CTRL_EXT_DRV_LOAD);"
    "    return OS_EOK;"
    "driver-loaded bit not cleared"
    "family-82574.c"
    "    return E1000eMacModify(controller, E1000E_CTRL_EXT, E1000E_CTRL_EXT_DRV_LOAD, 0);"
    "    return OS_EOK;"
    "lost card not told apart"
    "mac.c"
    "        controller->Hardware = E1000E_HARDWARE_LOST;
"
    ""
    "running receiver taken for a lost card"
    "mac.c"
    "    if (control == E1000E_ALL_BITS && receive == E1000E_ALL_BITS && transmit == E1000E_ALL_BITS) {"
    "    if (receive & E1000E_RCTL_EN) {"
    "lost card never found again"
    "mac.c"
    "        controller->Hardware = E1000E_HARDWARE_IDENTIFIED;
"
    "        controller->Family = controller->Family;
"
    "failed driver-loaded write ignored"
    "mac.c"
    "    status = controller->Family->TakeControl(controller);
    if (status != OS_EOK) {"
    "    status = controller->Family->TakeControl(controller);
    if (0) {"
    "address writes not kept apart"
    "mac.c"
    "    (void)E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    status = E1000eMacWrite(controller, E1000E_RAH0,"
    "    status = E1000eMacWrite(controller, E1000E_RAH0,"
    "station address not valid"
    "mac.c"
    " | E1000E_RAH0_VALID);"
    ");"
    "multicast table not cleared to its end"
    "mac.c"
    "i < E1000E_MTA_COUNT;"
    "i < E1000E_MTA_COUNT - 1;"
    "CRC left in the buffer"
    "mac.c"
    "E1000E_RCTL_BAM | E1000E_RCTL_SECRC"
    "E1000E_RCTL_BAM"
    "collision settings not cleared"
    "mac.c"
    "        E1000E_TCTL_CT_MASK | E1000E_TCTL_COLD_MASK,"
    "        0,"
    "receiver not turned on"
    "mac.c"
    "    status = E1000eMacModify(controller, E1000E_RCTL, 0, E1000E_RCTL_EN);"
    "    status = OS_EOK;"
    "transmitter not turned on"
    "mac.c"
    "    status = E1000eMacModify(controller, E1000E_TCTL, 0, E1000E_TCTL_EN);"
    "    status = OS_EOK;"
    "transmitter that stays off accepted"
    "mac.c"
    "    if (!(transmit & E1000E_TCTL_EN) || "
    "    if ("
    "receiver that stays off accepted"
    "mac.c"
    "!(receive & E1000E_RCTL_EN) || receive == E1000E_ALL_BITS"
    "receive == E1000E_ALL_BITS"
    "lost card started"
    "mac.c"
    " || receive == E1000E_ALL_BITS) {"
    ") {"
    "unread link counts as up"
    "link.c"
    "    return controller->Link.State == E1000E_LINK_KNOWN && controller"
    "    return controller"
    "lost card reported as a link"
    "link.c"
    "        state->State = E1000E_LINK_LOST;
        return status;"
    "        state->State = E1000E_LINK_LOST;
        return OS_EOK;"
    "failed family step reported as a link"
    "link.c"
    "trying again\", deviceId, status);
        return status;"
    "trying again\", deviceId, status);
        return OS_EOK;"
    "rings not polled"
    "process.c"
    "    EthernetPoll(&controller->Adapter);
"
    ""
    "rings polled every 100 ms without an interrupt"
    "process.c"
    "        E1000E_MAINTENANCE_INTERVAL_MS : E1000E_POLL_INTERVAL_MS;"
    "        E1000E_MAINTENANCE_INTERVAL_MS : E1000E_IDLE_INTERVAL_MS;"
    "abandoned card retried"
    "process.c"
    "    if (controller->State == E1000E_STATE_ABANDONED) {
        return status;"
    "    if (0) {
        return status;"
    "no reset before a run"
    "queues.c"
    "    // the card. The reset undoes the MAC settings, so they are written again.
    status = __ResetQueues(controller);"
    "    // the card. The reset undoes the MAC settings, so they are written again.
    status = OS_EOK;"
    "MAC not set up for a run"
    "queues.c"
    "    status = E1000eMacSetup(controller);
    if (status != OS_EOK) {
        return status;"
    "    status = OS_EOK;
    if (status != OS_EOK) {
        return status;"
    "frame settings left out"
    "queues.c"
    "    status = E1000eMacSetupFrames(controller);"
    "    status = OS_EOK;"
    "old descriptors kept"
    "queues.c"
    "    memset(queues->Storage.Data, 0, E1000E_STORAGE_SIZE);
"
    ""
    "ring memory allocated again"
    "queues.c"
    "    if (queues->Storage.Buffer == NULL) {"
    "    queues->Storage.Buffer = NULL;
    if (queues->Storage.Buffer == NULL) {"
    "high half of the RX ring lost"
    "queues.c"
    "(uint32_t)(receive >> 32)"
    "0"
    "high half of the TX ring lost"
    "queues.c"
    "(uint32_t)(transmit >> 32)"
    "0"
    "TX tail not cleared"
    "queues.c"
    "        { E1000E_TDT,   0 },
"
    ""
    "RX head not cleared"
    "queues.c"
    "        { E1000E_RDH,   0 },
"
    ""
    "queues not marked as running"
    "queues.c"
    "    queues->State = E1000E_QUEUES_RUNNING;
"
    ""
    "running marked only after the enable"
    "queues.c"
    "    queues->State = E1000E_QUEUES_RUNNING;
    status = E1000eMacStart(controller);
    if (status != OS_EOK) {
        return status;
    }
"
    "    status = E1000eMacStart(controller);
    if (status != OS_EOK) {
        return status;
    }
    queues->State = E1000E_QUEUES_RUNNING;
"
    "posted slots not handed over at the start"
    "queues.c"
    "    status = E1000eQueuesMoveReceiveTail(controller);"
    "    status = OS_EOK;"
    "card not started"
    "queues.c"
    "    status = E1000eMacStart(controller);"
    "    status = OS_EOK;"
    "slots dropped after a failed reset"
    "queues.c"
    "    status = E1000eMacReset(controller);
    if (status != OS_EOK) {
        return status;"
    "    status = E1000eMacReset(controller);
    if (status != OS_EOK) {
        memset(&queues->Receive, 0, sizeof(queues->Receive));
        return status;"
    "RX slots kept after the stop"
    "queues.c"
    "    memset(&queues->Receive, 0, sizeof(queues->Receive));
"
    ""
    "TX slots kept after the stop"
    "queues.c"
    "    memset(&queues->Transmit, 0, sizeof(queues->Transmit));
"
    ""
    "link lost after the stop"
    "queues.c"
    "    if (controller->State == E1000E_STATE_READY) {"
    "    if (0) {"
    "driver bit set again at teardown"
    "queues.c"
    "    if (controller->State == E1000E_STATE_READY) {"
    "    if (1) {"
    "failed setup fails the stop"
    "queues.c"
    "the link may read as down\",
                controller->Device->Base.Id, status);"
    "the link may read as down\",
                controller->Device->Base.Id, status);
            return status;"
    "RX tail one short"
    "queues.c"
    "controller->Queues.Receive.Producer % E1000E_RX_COUNT);"
    "(controller->Queues.Receive.Producer - 1U) % E1000E_RX_COUNT);"
    "RX tail not wrapped"
    "queues.c"
    "controller->Queues.Receive.Producer % E1000E_RX_COUNT);"
    "controller->Queues.Receive.Producer);"
    "full RX ring not noticed"
    "transfer.c"
    "    if (receive->Producer - receive->Consumer == E1000E_RX_CAPACITY) {"
    "    if (0) {"
    "full TX ring not noticed"
    "transfer.c"
    "    if (transmit->Producer - transmit->Consumer == E1000E_TX_CAPACITY) {"
    "    if (0) {"
    "one TX descriptor less used"
    "transfer.c"
    "    if (transmit->Producer - transmit->Consumer == E1000E_TX_CAPACITY) {"
    "    if (transmit->Producer - transmit->Consumer == E1000E_TX_CAPACITY - 1U) {"
    "finished bit kept in a posted descriptor"
    "transfer.c"
    "    descriptor->Address = address;
    descriptor->Status = 0;
    receive->Slots"
    "    descriptor->Address = address;
    receive->Slots"
    "finished bit kept in a TX descriptor"
    "transfer.c"
    "E1000E_TX_RS;
    descriptor->Status = 0;
"
    "E1000E_TX_RS;
"
    "failed RX hand-over ignored"
    "transfer.c"
    "        ERROR(\"e1000e %u: giving an RX slot to the card failed: %u\", controller->Device->Base.Id, status);
        return status;"
    "        ERROR(\"e1000e %u: giving an RX slot to the card failed: %u\", controller->Device->Base.Id, status);
        return OS_EOK;"
    "unmapped RX slot accepted"
    "transfer.c"
    "    if (!EthernetPacketHasDma(slot) || EthernetPacketSpace(slot) < E1000E_RX_BUFFER_SIZE) {"
    "    if (EthernetPacketSpace(slot) < E1000E_RX_BUFFER_SIZE) {"
    "small RX slot accepted"
    "transfer.c"
    " || EthernetPacketSpace(slot) < E1000E_RX_BUFFER_SIZE) {"
    " || EthernetPacketSpace(slot) < E1000E_RX_BUFFER_SIZE - 1U) {"
    "tail moved before the start"
    "transfer.c"
    "    if (controller->Queues.State != E1000E_QUEUES_RUNNING) {
        return OS_EOK;"
    "    if (0) {
        return OS_EOK;"
    "RX tail not moved by submit"
    "transfer.c"
    "    status = E1000eQueuesMoveReceiveTail(controller);
    return status"
    "    status = OS_EOK;
    return status"
    "failed RX tail write gives the slot back"
    "transfer.c"
    "    status = E1000eQueuesMoveReceiveTail(controller);
    return status == OS_EOK ? OS_EOK : OS_EINPROGRESS;"
    "    status = E1000eQueuesMoveReceiveTail(controller);
    return status;"
    "failed TX tail write gives the slot back"
    "transfer.c"
    "transmit->Producer % E1000E_TX_COUNT);
    return status == OS_EOK ? OS_EOK : OS_EINPROGRESS;"
    "transmit->Producer % E1000E_TX_COUNT);
    return status;"
    "short frame not padded"
    "transfer.c"
    "    if (length < ETHERNET_MIN_FRAME_SIZE) {"
    "    if (0) {"
    "old bytes sent as padding"
    "transfer.c"
    "    memset(frame + packetLength, 0, length - packetLength);
"
    "    (void)frame;
"
    "unmapped TX slot accepted"
    "transfer.c"
    "    if (!EthernetPacketHasDma(slot) || length > EthernetPacketSpace(slot)) {"
    "    if (length > EthernetPacketSpace(slot)) {"
    "padding outside the slot"
    "transfer.c"
    "    if (!EthernetPacketHasDma(slot) || length > EthernetPacketSpace(slot)) {"
    "    if (!EthernetPacketHasDma(slot)) {"
    "stall clock not started by the first frame"
    "transfer.c"
    "    if (transmit->Producer == transmit->Consumer) {"
    "    if (0) {"
    "stall clock restarted by every frame"
    "transfer.c"
    "    if (transmit->Producer == transmit->Consumer) {"
    "    if (1) {"
    "TX frame completed before it is sent"
    "transfer.c"
    "        if (!(E1000eQueuesTransmitDescriptor(controller, index)->Status & E1000E_TX_DD)) {"
    "        if (0) {"
    "padded length reported"
    "transfer.c"
    "        EthernetComplete(device, slot, OS_EOK, EthernetPacketLength(slot));"
    "        EthernetComplete(device, slot, OS_EOK, EthernetPacketLength(slot) < 60 ? 60 : EthernetPacketLength(slot));"
    "progress not noticed"
    "transfer.c"
    "    if (completed != 0 || !E1000eLinkIsUp(controller)) {"
    "    if (completed > E1000E_TX_COUNT || !E1000eLinkIsUp(controller)) {"
    "down link counts as a stall"
    "transfer.c"
    "    if (completed != 0 || !E1000eLinkIsUp(controller)) {"
    "    if (completed != 0) {"
    "empty TX ring stalls"
    "transfer.c"
    "    if (transmit->Consumer == transmit->Producer || now"
    "    if (now"
    "stall check never fires"
    "transfer.c"
    "    return OS_ETIMEOUT;"
    "    return OS_EOK;"
    "stall time 1 ms short"
    "transfer.c"
    "transmit->ProgressAt <= E1000E_TX_STALL_TIMEOUT_MS"
    "transmit->ProgressAt < E1000E_TX_STALL_TIMEOUT_MS"
    "part of a frame accepted"
    "transfer.c"
    "        receive->State = E1000E_RECEIVE_FRAME_REST;
        return false;"
    "        receive->State = E1000E_RECEIVE_FRAME_REST;
        return true;"
    "last part of a frame accepted"
    "transfer.c"
    "    return previous == E1000E_RECEIVE_FRAME_START;"
    "    (void)previous;
    return true;"
    "everything after a split frame dropped"
    "transfer.c"
    "    receive->State = E1000E_RECEIVE_FRAME_START;
"
    ""
    "frames for us dropped"
    "transfer.c"
    "    return !memcmp(frame, controller->Mac, E1000E_MAC_ADDRESS_SIZE) ||
           !memcmp"
    "    return !memcmp"
    "broadcast dropped"
    "transfer.c"
    "           !memcmp(frame, g_broadcastAddress, E1000E_MAC_ADDRESS_SIZE);"
    "           g_broadcastAddress[0] == 0;"
    "frames for others accepted"
    "transfer.c"
    "    if (valid && __AddressedToUs(controller, EthernetPacketBytes(slot))) {"
    "    if (valid) {"
    "damaged frame accepted"
    "transfer.c"
    "        !(descriptor->Errors & E1000E_RX_FRAME_ERRORS) &&
"
    ""
    "frame below 14 bytes accepted"
    "transfer.c"
    "        length >= ETHERNET_HEADER_SIZE && length"
    "        length"
    "frame above 1514 bytes accepted"
    "transfer.c"
    " && length <= ETHERNET_FRAME_SIZE;"
    ";"
    "length of the card not limited"
    "transfer.c"
    "length < E1000E_RX_BUFFER_SIZE ? length : E1000E_RX_BUFFER_SIZE;"
    "length;"
    "slot read before it is taken back"
    "transfer.c"
    "    status = EthernetPacketEndDma(slot, written);"
    "    (void)written;
    status = OS_EOK;"
    "failed take-back ignored"
    "transfer.c"
    "    status = EthernetPacketEndDma(slot, written);
    if (status != OS_EOK) {"
    "    status = EthernetPacketEndDma(slot, written);
    if (0) {"
    "drop reasons swapped"
    "transfer.c"
    "valid ? EthernetReceiveFiltered : EthernetReceiveError"
    "valid ? EthernetReceiveError : EthernetReceiveFiltered"
    "slot of a dropped frame lost"
    "transfer.c"
    "    // __PostReceive logs its own failure.
    status = __PostReceive(controller, slot);"
    "    // __PostReceive logs its own failure.
    status = OS_EOK;"
    "slot that cannot be posted again lost"
    "transfer.c"
    "        EthernetComplete(device, slot, status, 0);
    }
}"
    "    }
}"
    "unfinished RX descriptor taken"
    "transfer.c"
    "        if (!(descriptor->Status & E1000E_RX_DD)) {"
    "        if (0) {"
    "tail not moved after a drop"
    "transfer.c"
    "    if (receive->Producer == posted) {"
    "    if (1) {"
    "tail moved on every pass"
    "transfer.c"
    "    if (receive->Producer == posted) {"
    "    if (0) {"
    "stopped queues polled"
    "transfer.c"
    "    if (controller->Queues.State != E1000E_QUEUES_RUNNING) {
        return;"
    "    if (controller == NULL) {
        return;"
    "lost card not noticed by the poll"
    "interrupt.c"
    "        return E1000eRegisterRead(&controller->Registers, E1000E_ICR) & ~E1000E_ICR_INT_ASSERTED;"
    "        return E1000eRegisterRead(&controller->Registers, E1000E_ICR) == E1000E_ALL_BITS ? 0 : 0;"
    "handler assumed while polling"
    "interrupt.c"
    " & ~E1000E_ICR_INT_ASSERTED;"
    ";"
    "lost card reports lost frames"
    "process.c"
    "    if (controller->Link.State != E1000E_LINK_LOST && (causes & E1000E_ICR_RXO)) {"
    "    if (causes & E1000E_ICR_RXO) {"
    "lost frames not reported"
    "process.c"
    "    if (controller->Link.State != E1000E_LINK_LOST && (causes & E1000E_ICR_RXO)) {"
    "    if (0) {"
    "stall does not fault the session"
    "transfer.c"
    "    status = __PollTransmit(device);
    if (status != OS_EOK) {
        EthernetFault(device, status);
        return;"
    "    status = __PollTransmit(device);
    if (status != OS_EOK) {
        return;"
    "failed tail write in the poll ignored"
    "transfer.c"
    "    status = __PollReceive(device);
    if (status != OS_EOK) {"
    "    status = __PollReceive(device);
    if (0) {"
    "DMA context limited to 32 bits"
    "controller.c"
    "    status = DMAOpen(deviceId, UINT64_MAX,"
    "    status = DMAOpen(deviceId, UINT32_MAX,"
    "bus mastering not turned on"
    "controller.c"
    "    status = DeviceSetStage(deviceId, DeviceStart);"
    "    status = OS_EOK;"
    "slots not mapped for the card"
    "controller.c"
    "    controller->Adapter.Dma = controller->Dma;
"
    ""
    "no room asked for behind a frame"
    "controller.c"
    "    .Tailroom = E1000E_RX_TAILROOM,"
    "    .Tailroom = 0,"
    "checksum offload offered"
    "controller.c"
    "    .Features = 0
"
    "    .Features = 4
"
    "failed registration ignored"
    "controller.c"
    "publishing the network adapter failed: %u\", deviceId, status);
    }
    return status;"
    "publishing the network adapter failed: %u\", deviceId, status);
    }
    return OS_EOK;"
    "adapter still published during teardown"
    "controller.c"
    "        EthernetUnregister(&controller->Adapter);
"
    ""
    "firmware not told at teardown"
    "controller.c"
    "        status = controller->Family->ReleaseControl(controller);"
    "        status = OS_EOK;"
    "failed release of control ignored"
    "controller.c"
    "        status = controller->Family->ReleaseControl(controller);
        if (status != OS_EOK) {"
    "        status = controller->Family->ReleaseControl(controller);
        if (0) {"
    "stopped card given up"
    "controller.c"
    "    if (controller->Hardware != E1000E_HARDWARE_LOST) {
        return status;"
    "    if (0) {
        return status;"
    "lost card retried for ever"
    "controller.c"
    "    if (controller->Hardware != E1000E_HARDWARE_LOST) {
        return status;"
    "    if (1) {
        return status;"
    "bus mastering left on for a lost card"
    "controller.c"
    "    (void)__StopDevice(controller);
"
    ""
    "memory of a lost card released"
    "controller.c"
    "    controller->State = E1000E_STATE_ABANDONED;
"
    "    controller->State = E1000E_STATE_STOPPED;
    if (controller != NULL) {
        return OS_EOK;
    }
"
    "abandoned card torn down again"
    "controller.c"
    "    if (controller->State == E1000E_STATE_ABANDONED) {
        return OS_EDEVFAULT;"
    "    if (controller->State == E1000E_STATE_ABANDONED) {
        controller->State = E1000E_STATE_STOPPING;"
    "adapter state not released"
    "controller.c"
    "    status = EthernetCleanup(&controller->Adapter);"
    "    status = OS_EOK;"
    "rings not freed"
    "controller.c"
    "    status = DMAFree(&controller->Queues.Storage.Buffer);"
    "    status = OS_EOK;"
    "DMA context not closed"
    "controller.c"
    "    status = DMAClose(&controller->Dma);"
    "    status = OS_EOK;"
    "shortest wait not used"
    "main.c"
    "        if (wanted < interval) {"
    "        if (0) {"
    "unload waits for a lost card"
    "main.c"
    "        if (controller->State == E1000E_STATE_ABANDONED) {"
    "        if (0) {"
    "protocol offered for any device"
    "main.c"
    "    if (EthernetFindDevice(deviceId) != NULL) {"
    "    if (1) {"
    "protocol not offered"
    "main.c"
    "    if (EthernetFindDevice(deviceId) != NULL) {"
    "    if (0) {"
    "wrong TXDW bit"
    "registers.h"
    "E1000E_ICR_TXDW         (1U << 0)"
    "E1000E_ICR_TXDW         (1U << 1)"
    "wrong LSC bit"
    "registers.h"
    "E1000E_ICR_LSC          (1U << 2)"
    "E1000E_ICR_LSC          (1U << 1)"
    "wrong RXSEQ bit"
    "registers.h"
    "E1000E_ICR_RXSEQ        (1U << 3)"
    "E1000E_ICR_RXSEQ        (1U << 5)"
    "wrong RXDMT0 bit"
    "registers.h"
    "E1000E_ICR_RXDMT0       (1U << 4)"
    "E1000E_ICR_RXDMT0       (1U << 5)"
    "wrong RXT0 bit"
    "registers.h"
    "E1000E_ICR_RXT0         (1U << 7)"
    "E1000E_ICR_RXT0         (1U << 8)"
    "wrong INT_ASSERTED bit"
    "registers.h"
    "E1000E_ICR_INT_ASSERTED (1U << 31)"
    "E1000E_ICR_INT_ASSERTED (1U << 30)"
    "wrong ITR offset"
    "registers.h"
    "E1000E_ITR       0x00C4U"
    "E1000E_ITR       0x00C8U"
    "wrong ITR value"
    "registers.h"
    "E1000E_ITR_50_US 195U"
    "E1000E_ITR_50_US 50U"
    "wrong IMS offset"
    "registers.h"
    "E1000E_IMS 0x00D0U"
    "E1000E_IMS 0x00C8U"
    "wrong IMC offset"
    "registers.h"
    "E1000E_IMC 0x00D8U"
    "E1000E_IMC 0x00E0U"
    "interrupts not limited"
    "mac.c"
    "    status = E1000eMacWrite(controller, E1000E_ITR, E1000E_ITR_50_US);"
    "    status = OS_EOK;"
    "RXO not enabled"
    "interrupt.h"
    "E1000E_ICR_RXSEQ | E1000E_ICR_RXO | "
    "E1000E_ICR_RXSEQ | "
    "MSI not asked for"
    "interrupt.h"
    "(INTERRUPT_STRATEGY_MSI | INTERRUPT_STRATEGY_INTx)"
    "(INTERRUPT_STRATEGY_INTx)"
    "INTx not asked for"
    "interrupt.h"
    "(INTERRUPT_STRATEGY_MSI | INTERRUPT_STRATEGY_INTx)"
    "(INTERRUPT_STRATEGY_MSI)"
    "MSI-X asked for"
    "interrupt.h"
    "(INTERRUPT_STRATEGY_MSI | INTERRUPT_STRATEGY_INTx)"
    "(INTERRUPT_STRATEGY_ANY)"
    "interrupt of another device taken"
    "interrupt.c"
    "(!(causes & E1000E_ICR_INT_ASSERTED) || causes == E1000E_ALL_BITS)"
    "(causes == E1000E_ALL_BITS)"
    "lost card keeps the line"
    "interrupt.c"
    "(!(causes & E1000E_ICR_INT_ASSERTED) || causes == E1000E_ALL_BITS)"
    "(!(causes & E1000E_ICR_INT_ASSERTED))"
    "INT_ASSERTED checked for an MSI"
    "interrupt.c"
    "    if (shared->Mode == INTERRUPT_STRATEGY_INTx &&
        (!"
    "    if ((!"
    "handler leaves the causes on"
    "interrupt.c"
    "    status = interruptTable->WriteIoSpace(registers, E1000E_IMC, E1000E_ALL_BITS, E1000E_REGISTER_SIZE);"
    "    status = OS_EOK;"
    "only the read causes switched off"
    "interrupt.c"
    "E1000E_IMC, E1000E_ALL_BITS, E1000E_REGISTER_SIZE)"
    "E1000E_IMC, causes, E1000E_REGISTER_SIZE)"
    "write not flushed for INTx"
    "interrupt.c"
    "    if (shared->Mode == INTERRUPT_STRATEGY_INTx) {"
    "    if (0) {"
    "write flushed for MSI"
    "interrupt.c"
    "    if (shared->Mode == INTERRUPT_STRATEGY_INTx) {"
    "    if (1) {"
    "causes of an earlier interrupt lost"
    "interrupt.c"
    "    atomic_fetch_or(&shared->Causes, causes | E1000E_ICR_INT_ASSERTED);"
    "    atomic_store(&shared->Causes, causes | E1000E_ICR_INT_ASSERTED);"
    "empty MSI not recorded"
    "interrupt.c"
    "    atomic_fetch_or(&shared->Causes, causes | E1000E_ICR_INT_ASSERTED);"
    "    atomic_fetch_or(&shared->Causes, causes);"
    "event not raised"
    "interrupt.c"
    "    status = interruptTable->EventSignal(resources->HandleResource);"
    "    status = OS_EOK;"
    "raised event counted as a failure"
    "interrupt.c"
    "    if (status != OS_EOK && status != OS_EINCOMPLETE) {"
    "    if (status != OS_EOK) {"
    "event raised already counted as a failure"
    "interrupt.c"
    "    if (status != OS_EOK && status != OS_EINCOMPLETE) {"
    "    if (status != OS_EINCOMPLETE) {"
    "failures of the handler not counted"
    "interrupt.c"
    "    if (failures != 0) {
        atomic_fetch_add"
    "    if (0) {
        atomic_fetch_add"
    "failures of the handler not logged"
    "interrupt.c"
    "    if (failures != 0) {
        ERROR"
    "    if (0) {
        ERROR"
    "failures of the handler logged again"
    "interrupt.c"
    "    failures = atomic_exchange(&interrupt->Shared.Failures, 0);"
    "    failures = atomic_load(&interrupt->Shared.Failures);"
    "event left blocking"
    "interrupt.c"
    "    result = ioctl(interrupt->EventDescriptor, FIONBIO, &nonBlocking);"
    "    result = nonBlocking - 1;"
    "event leaked when it stays blocking"
    "interrupt.c"
    "non-blocking failed: %i\", deviceId, result);
        __CloseDescriptor(controller);
"
    "non-blocking failed: %i\", deviceId, result);
"
    "event leaked when it is not in the I/O set"
    "interrupt.c"
    "to the I/O set failed: %i\", deviceId, result);
        __CloseDescriptor(controller);
"
    "to the I/O set failed: %i\", deviceId, result);
"
    "failed allocation ignored"
    "interrupt.c"
    "    if (status != OS_EOK) {
        ERROR(\"e1000e %u: allocating an interrupt"
    "    if (0) {
        ERROR(\"e1000e %u: allocating an interrupt"
    "handler does not know its mode"
    "interrupt.c"
    "    interrupt->Shared.Mode = DeviceInterruptGetPciMode(&interrupt->Source);
"
    ""
    "failed handler setup ignored"
    "interrupt.c"
    "    status = __InstallHandler(controller);
    if (status != OS_EOK) {"
    "    status = __InstallHandler(controller);
    if (0) {"
    "failed interrupt enable ignored"
    "interrupt.c"
    "    if (status != OS_EOK) {
        ERROR(\"e1000e %u: enabling the interrupt"
    "    if (0) {
        ERROR(\"e1000e %u: enabling the interrupt"
    "event closed under a live handler"
    "interrupt.c"
    "    if (status != OS_EOK) {
        ERROR(\"e1000e %u: releasing the interrupt"
    "    if (0) {
        ERROR(\"e1000e %u: releasing the interrupt"
    "event left in the I/O set"
    "interrupt.c"
    "    result = __UpdateLoop(controller, IOSET_DEL);"
    "    result = 0;"
    "event not closed"
    "interrupt.c"
    "    __CloseDescriptor(controller);
    interrupt->State = E1000E_INTERRUPT_NONE;"
    "    interrupt->State = E1000E_INTERRUPT_NONE;"
    "event of another controller taken"
    "interrupt.c"
    "           controller->Interrupt.EventDescriptor == descriptor;"
    "           descriptor >= 0;"
    "closed event still taken"
    "interrupt.c"
    "    return controller->Interrupt.State != E1000E_INTERRUPT_NONE &&
"
    "    return
"
    "event not reset"
    "interrupt.c"
    "    if (read(descriptor, &signal, sizeof(signal)) != sizeof(signal)) {"
    "    if ((signal = 0) != 0) {"
    "event read without a signal"
    "interrupt.c"
    "    if (raised <= 0) {"
    "    if (raised < 0) {"
    "causes read from under the handler"
    "interrupt.c"
    "    if (interrupt->State != E1000E_INTERRUPT_ENABLED) {"
    "    if (1) {"
    "stopped card polled for causes"
    "interrupt.c"
    "controller->Queues.State != E1000E_QUEUES_RUNNING || controller->Link.State == E1000E_LINK_LOST) {"
    "controller->Link.State == E1000E_LINK_LOST) {"
    "lost card polled for causes"
    "interrupt.c"
    "controller->Queues.State != E1000E_QUEUES_RUNNING || controller->Link.State == E1000E_LINK_LOST) {"
    "controller->Queues.State != E1000E_QUEUES_RUNNING) {"
    "causes handled twice"
    "interrupt.c"
    "    return atomic_exchange(&interrupt->Shared.Causes, 0);"
    "    return atomic_load(&interrupt->Shared.Causes);"
    "causes enabled without a handler"
    "interrupt.c"
    "    if (controller->Interrupt.State != E1000E_INTERRUPT_ENABLED ||
        controller->Queues.State"
    "    if (controller->Queues.State"
    "causes enabled on a stopped card"
    "interrupt.c"
    "    if (controller->Interrupt.State != E1000E_INTERRUPT_ENABLED ||
        controller->Queues.State != E1000E_QUEUES_RUNNING) {"
    "    if (controller->Interrupt.State != E1000E_INTERRUPT_ENABLED) {"
    "causes off after a start"
    "queues.c"
    "    return E1000eInterruptEnableCauses(controller);"
    "    return OS_EOK;"
    "link change waits for the regular read"
    "process.c"
    "    if ((causes & E1000E_ICR_LSC) || now >= controller->Link.NextPoll) {"
    "    if (now >= controller->Link.NextPoll) {"
    "receive errors not reported"
    "process.c"
    "    if (E1000eLinkIsUp(controller) && (causes & E1000E_ICR_RXSEQ)) {"
    "    if (0) {"
    "receive errors of a down link reported"
    "process.c"
    "    if (E1000eLinkIsUp(controller) && (causes & E1000E_ICR_RXSEQ)) {"
    "    if (causes & E1000E_ICR_RXSEQ) {"
    "causes written on every pass"
    "process.c"
    "    if (!(causes & E1000E_ICR_INT_ASSERTED)) {"
    "    if (0) {"
    "causes not switched on again"
    "process.c"
    "    if (!(causes & E1000E_ICR_INT_ASSERTED)) {"
    "    if (1) {"
    "causes on before the rings are empty"
    "process.c"
    "    EthernetPoll(&controller->Adapter);
"
    "    (void)E1000eInterruptEnableCauses(controller);
    EthernetPoll(&controller->Adapter);
"
    "failed enable of the causes ignored"
    "process.c"
    "    status = E1000eInterruptEnableCauses(controller);
    if (status != OS_EOK) {"
    "    status = E1000eInterruptEnableCauses(controller);
    if (0) {"
    "event reset after the causes are taken"
    "process.c"
    "    E1000eInterruptResetEvent(controller);
    if (controller->State == E1000E_STATE_READY) {
        __ServiceController(controller, DDKGetTimeMs(OSTimeSource_MONOTONIC));
    }
"
    "    if (controller->State == E1000E_STATE_READY) {
        __ServiceController(controller, DDKGetTimeMs(OSTimeSource_MONOTONIC));
    }
    E1000eInterruptResetEvent(controller);
"
    "late wake-up served during the teardown"
    "process.c"
    "    E1000eInterruptResetEvent(controller);
    if (controller->State == E1000E_STATE_READY) {"
    "    E1000eInterruptResetEvent(controller);
    if (1) {"
    "polled every 10 ms with an interrupt"
    "process.c"
    "        E1000E_MAINTENANCE_INTERVAL_MS : E1000E_POLL_INTERVAL_MS;"
    "        E1000E_POLL_INTERVAL_MS : E1000E_POLL_INTERVAL_MS;"
    "missing interrupt ends the creation"
    "controller.c"
    "    return E1000eInterruptUnregister(controller);
}"
    "    (void)E1000eInterruptUnregister(controller);
    return status;
}"
    "partial interrupt kept while polling"
    "controller.c"
    "    return E1000eInterruptUnregister(controller);
}"
    "    return OS_EOK;
}"
    "failed interrupt release ignored at the creation"
    "controller.c"
    "    status = __SetupInterrupt(controller, E1000E_INTERRUPT_MODES);
    if (status != OS_EOK) {"
    "    status = __SetupInterrupt(controller, E1000E_INTERRUPT_MODES);
    if (0) {"
    "interrupt not released at the teardown"
    "controller.c"
    "    status = E1000eInterruptUnregister(controller);"
    "    status = OS_EOK;"
    "failed interrupt release ignored at the teardown"
    "controller.c"
    "    status = E1000eInterruptUnregister(controller);
    if (status != OS_EOK) {"
    "    status = E1000eInterruptUnregister(controller);
    if (0) {"
    "event without a signal handled"
    "main.c"
    "    if (event == NULL || !(event->events & IOSETSYN)) {"
    "    if (event == NULL) {"
    "foreign event kept from the server"
    "main.c"
    "    oserr_t             status = OS_ENOENT;

    if (event == NULL"
    "    oserr_t             status = OS_EOK;

    if (event == NULL"
    "wake-up not reported as handled"
    "main.c"
    "            E1000eControllerProcessInterrupt(controller);
            status = OS_EOK;"
    "            E1000eControllerProcessInterrupt(controller);"
)

# Copies the drivers and the tests to $mutant, and changes one text in the copy:
# the file under modules/eth/e1000e, the text and its replacement. The tests
# include the driver headers by relative path, so they are copied next to the
# changed driver.
mutant="$temporary/mutant"
make_mutant() {
    rm -rf "$mutant"
    mkdir -p "$mutant/modules/eth" "$mutant/testing/ethernet"
    cp -r "$root/modules/eth/common" "$root/modules/eth/e1000e" "$mutant/modules/eth/"
    cp "$root"/testing/ethernet/e1000e_* "$mutant/testing/ethernet/"
    MUTANT_FILE="$mutant/modules/eth/e1000e/$1" BEFORE="$2" AFTER="$3" python3 -c '
import os
path = os.environ["MUTANT_FILE"]
text = open(path).read()
assert text.count(os.environ["BEFORE"]) == 1, os.environ["BEFORE"]
open(path, "w").write(text.replace(os.environ["BEFORE"], os.environ["AFTER"]))
'
}

# Only a failed check counts. A build error, a sanitizer report or a timeout is
# not evidence that a check saw the change.
expect_failed_check() {
    if ! grep -q "^line [0-9]*:" "$temporary/output" ||
       grep -q "Sanitizer\|runtime error:\|error:" "$temporary/output"; then
        echo "Mutation did not fail a check: $1" >&2
        cat "$temporary/output" >&2
        exit 1
    fi
    echo "e1000e mutation rejected: $1"
}

for ((i = 0; i < ${#mutations[@]}; i += 4)); do
    name=${mutations[i]}
    make_mutant "${mutations[i + 1]}" "${mutations[i + 2]}" "${mutations[i + 3]}"
    if build_and_run "$mutant"; then
        echo "Mutation survived: $name" >&2
        exit 1
    fi
    expect_failed_check "$name"
done

# The rule of the polling build shows only in that build.
name="interrupt asked for in a polling build"
make_mutant controller.c "    if (modes == 0) {" "    if (0) {"
build "$mutant" -DE1000E_INTERRUPT_MODES=0x0
if timeout 60 "$temporary/e1000e" modes >> "$temporary/output" 2>&1; then
    echo "Mutation survived: $name" >&2
    exit 1
fi
expect_failed_check "$name"

# A handler that logs calls into the module and reaches its message text, which
# only the object code shows.
name="fast handler logs"
make_mutant interrupt.c "        failures++;
    }

    if (failures != 0) {" "        ERROR(\"e1000e: the signal failed\");
    }

    if (failures != 0) {"
if [[ ! -x ${VALI_CLANG:-/usr/local/valicc/bin/clang} ]] || ! command -v llvm-objdump >/dev/null; then
    echo "The Vali compiler or llvm-objdump is missing, mutation skipped: $name"
elif check_fast_handler "$mutant/modules/eth/e1000e" > "$temporary/output" 2>&1; then
    echo "Mutation survived: $name" >&2
    exit 1
else
    grep -q "reaches outside its page" "$temporary/output" || { cat "$temporary/output" >&2; exit 1; }
    echo "e1000e mutation rejected: $name"
fi
