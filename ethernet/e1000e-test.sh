#!/usr/bin/env bash
# Host tests for the e1000e Ethernet driver (modules/eth/e1000e). Runs
# e1000e_test.c, e1000e_pch_test.c, e1000e_rings_test.c, e1000e_checksum_test.c and
# e1000e_interrupt_test.c, which build the whole driver and the common MDIO and PHY
# code against the model of the cards in e1000e_model.c. Also checks the builds that limit the interrupt modes, the
# diagnostic build, and the object code of the fast interrupt handler. With
# --mutation-check, every listed change to the driver must make a test fail a
# check. --jobs N checks N of the changes at the same time. Each job needs memory
# for one sanitizer build and test run.
set -euo pipefail
if [[ $# -gt 0 && $1 != --mutation-check ]] || [[ $# -gt 1 && $2 != --jobs ]] ||
   [[ $# == 2 || $# -gt 3 ]] || [[ $# == 3 && ! $3 =~ ^[1-9][0-9]*$ ]]; then
    echo "Usage: $0 [--mutation-check [--jobs N]]" >&2
    exit 2
fi
jobs=${3:-1}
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
               librt/libgracht/include librt/libddk/system/include librt/libddk/eth/include librt/libds/include librt/libusb/include; do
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
        "$tree/testing/ethernet/e1000e_checksum_test.c" "$tree/testing/ethernet/e1000e_interrupt_test.c" \
        "$tree/testing/ethernet/e1000e_model.c" "$tree/testing/ethernet/e1000e_pch_test.c" \
        "$driver/controller.c" "$driver/diagnostics.c" "$driver/family.c" "$driver/family-82574.c" \
        "$driver/family-pch.c" "$driver/family-pch-phy.c" \
        "$driver/interrupt.c" "$driver/link.c" "$driver/mac.c" "$driver/main.c" "$driver/mdio.c" \
        "$driver/process.c" "$driver/queues.c" "$driver/transfer.c" \
        "$root/librt/libddk/eth/mdio.c" "$root/librt/libddk/eth/phy.c" "$root/librt/libddk/eth/phy-broadcom.c" "$root/librt/libds/list.c" \
        -Wl,--gc-sections -Wl,--wrap=calloc -Wl,--wrap=ioctl -Wl,--wrap=read -Wl,--wrap=close \
        -o "$temporary/e1000e" > "$temporary/output" 2>&1
}

# Builds and runs the test, once for the 82574L and once for the I217, I218 and
# I219. Returns zero if both pass, with the output in $temporary/output.
build_and_run() {
    build "$1" || return 1
    timeout 60 "$temporary/e1000e" "$1/modules/eth/e1000e/e1000e.yaml" >> "$temporary/output" 2>&1 || return 1
    timeout 60 "$temporary/e1000e" pch >> "$temporary/output" 2>&1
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
        for include in libc libos libds libgracht; do
            target+=(-I "$root/librt/$include/include")
        done
        target+=(-I "$root/librt/libddk/system/include" -I "$root/librt/libddk/eth/include")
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

# Each mutation is: name, the file as a path from modules/eth/e1000e, the exact
# text in that file, its replacement.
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
      - 0x150d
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
    "mac.c"
    "fixes[i].Set);
        if (status != OS_EOK) {"
    "fixes[i].Set);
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
    "    // the middle of a PCIe request can block the bus.
    status = E1000eMacWrite(controller, E1000E_IMC, E1000E_ALL_BITS);"
    "    // the middle of a PCIe request can block the bus.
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
    "    return __Transaction(context, __Command(E1000E_MDIC_WRITE, address, reg) | value, &result);"
    "    return __Transaction(context, __Command(E1000E_MDIC_READ, address, reg) | value, &result);"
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
    "link.c"
    "        .MaxSpeed = 0"
    "        .MaxSpeed = 100"
    "MII mode given to the PHY"
    "link.c"
    "EthernetPhyModeGmii"
    "EthernetPhyModeMii"
    "failed PHY setup ignored"
    "link.c"
    "setting up the PHY at address %u failed: %u\", deviceId, family->PhyAddress, status);
        return status;"
    "setting up the PHY at address %u failed: %u\", deviceId, family->PhyAddress, status);"
    "other PHY not logged"
    "link.c"
    "    if ((controller->Phy.Id & family->PhyIdMask) != family->PhyId) {"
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
    "E1000E_CTRL_EXT_DRV_LOAD    (1U << 28)"
    "E1000E_CTRL_EXT_DRV_LOAD    (1U << 27)"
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
    "mac.c"
    "    return E1000eMacModify(controller, E1000E_CTRL_EXT, 0, E1000E_CTRL_EXT_DRV_LOAD);"
    "    return OS_EOK;"
    "driver-loaded bit not cleared"
    "mac.c"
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
    "i < controller->Family->MulticastCount;"
    "i < controller->Family->MulticastCount - 1;"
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
    "    // settings, so they are written again.
    status = __ResetQueues(controller);"
    "    // settings, so they are written again.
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
    "    if (E1000E_TX_CAPACITY - (transmit->Producer - transmit->Consumer) < needed) {"
    "    if (needed == 0) {"
    "one TX descriptor less used"
    "transfer.c"
    "    if (E1000E_TX_CAPACITY - (transmit->Producer - transmit->Consumer) < needed) {"
    "    if (E1000E_TX_CAPACITY - (transmit->Producer - transmit->Consumer) <= needed) {"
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
    "    if (controller->Queues.State == E1000E_QUEUES_RUNNING) {"
    "    if (1) {"
    "end of the batch not passed to the driver"
    "controller.c"
    "    .Poll = E1000eTransferPoll,
    .BatchEnd = E1000eTransferBatchEnd
"
    "    .Poll = E1000eTransferPoll
"
    "RX batch not handed over"
    "transfer.c"
    "        controller->Queues.Receive.Tail = E1000E_TAIL_BEHIND;"
    "        controller->Queues.Receive.Tail = E1000E_TAIL_CURRENT;"
    "TX batch not handed over"
    "transfer.c"
    "    transmit->Tail = E1000E_TAIL_BEHIND;
"
    ""
    "RX tail moved for every slot"
    "transfer.c"
    "        controller->Queues.Receive.Tail = E1000E_TAIL_BEHIND;"
    "        controller->Queues.Receive.Tail = E1000E_TAIL_BEHIND;
        (void)E1000eQueuesMoveReceiveTail(controller);"
    "TX tail moved for every frame"
    "transfer.c"
    "    transmit->Tail = E1000E_TAIL_BEHIND;
"
    "    transmit->Tail = E1000E_TAIL_BEHIND;
    (void)E1000eMacWrite(controller, E1000E_TDT, transmit->Producer % E1000E_TX_COUNT);
"
    "RX tail written for a batch without slots"
    "transfer.c"
    "    if (receive->Tail == E1000E_TAIL_BEHIND) {"
    "    if (1) {"
    "TX tail written for a batch without frames"
    "transfer.c"
    "    if (transmit->Tail == E1000E_TAIL_BEHIND) {"
    "    if (1) {"
    "RX tail written again by the next batch"
    "transfer.c"
    "        receive->Tail = E1000E_TAIL_CURRENT;
"
    ""
    "TX tail written again by the next batch"
    "transfer.c"
    "        transmit->Tail = E1000E_TAIL_CURRENT;
"
    ""
    "failed RX tail write written again by the next batch"
    "transfer.c"
    "        status = E1000eQueuesMoveReceiveTail(controller);
        if (status != OS_EOK) {"
    "        status = E1000eQueuesMoveReceiveTail(controller);
        if (status != OS_EOK) {
            receive->Tail = E1000E_TAIL_BEHIND;"
    "failed TX tail write written again by the next batch"
    "transfer.c"
    "transmit->Producer % E1000E_TX_COUNT);
        if (status != OS_EOK) {"
    "transmit->Producer % E1000E_TX_COUNT);
        if (status != OS_EOK) {
            transmit->Tail = E1000E_TAIL_BEHIND;"
    "failed RX tail write ignored"
    "transfer.c"
    "        status = E1000eQueuesMoveReceiveTail(controller);
        if (status != OS_EOK) {"
    "        status = E1000eQueuesMoveReceiveTail(controller);
        if (0) {"
    "failed TX tail write ignored"
    "transfer.c"
    "transmit->Producer % E1000E_TX_COUNT);
        if (status != OS_EOK) {"
    "transmit->Producer % E1000E_TX_COUNT);
        if (0) {"
    "failed RX tail write gives a slot back"
    "transfer.c"
    "        status = E1000eQueuesMoveReceiveTail(controller);
        if (status != OS_EOK) {"
    "        status = E1000eQueuesMoveReceiveTail(controller);
        if (status != OS_EOK) {
            EthernetComplete(device, receive->Slots[(receive->Producer - 1U) % E1000E_RX_COUNT], status, 0);"
    "failed TX tail write gives a slot back"
    "transfer.c"
    "transmit->Producer % E1000E_TX_COUNT);
        if (status != OS_EOK) {"
    "transmit->Producer % E1000E_TX_COUNT);
        if (status != OS_EOK) {
            EthernetComplete(device, transmit->Slots[(transmit->Producer - 1U) % E1000E_TX_COUNT], status, 0);"
    "TX tail in front of the last data descriptor"
    "transfer.c"
    "E1000E_TDT, transmit->Producer % E1000E_TX_COUNT);"
    "E1000E_TDT, (transmit->Producer - 1U) % E1000E_TX_COUNT);"
    "TX tail not wrapped"
    "transfer.c"
    "E1000E_TDT, transmit->Producer % E1000E_TX_COUNT);"
    "E1000E_TDT, transmit->Producer);"
    "missing RX tail write kept over the stop"
    "queues.c"
    "    memset(&queues->Receive, 0, sizeof(queues->Receive));
"
    "    memset(&queues->Receive, 0, __builtin_offsetof(E1000eReceiveQueue_t, Tail));
"
    "missing TX tail write kept over the stop"
    "queues.c"
    "    memset(&queues->Transmit, 0, sizeof(queues->Transmit));
"
    "    memset(&queues->Transmit, 0, __builtin_offsetof(E1000eTransmitQueue_t, Tail));
"
    "short frame not padded"
    "transfer.c"
    "    if (length < minimum) {"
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
    "RXCSUM not written"
    "mac.c"
    "    status = E1000eMacWrite(controller, E1000E_RXCSUM, E1000E_RXCSUM_IPOFL | E1000E_RXCSUM_TUOFL);"
    "    status = OS_EOK;"
    "IPv4 header not checked by the card"
    "mac.c"
    "E1000E_RXCSUM_IPOFL | E1000E_RXCSUM_TUOFL"
    "E1000E_RXCSUM_TUOFL"
    "TCP and UDP not checked by the card"
    "mac.c"
    "E1000E_RXCSUM_IPOFL | E1000E_RXCSUM_TUOFL"
    "E1000E_RXCSUM_IPOFL"
    "failed RXCSUM write ignored"
    "mac.c"
    "E1000E_RXCSUM_IPOFL | E1000E_RXCSUM_TUOFL);
    if (status != OS_EOK) {"
    "E1000E_RXCSUM_IPOFL | E1000E_RXCSUM_TUOFL);
    if (0) {"
    "checksum request ignored"
    "transfer.c"
    "    fillChecksum = EthernetPacketTxChecksum(slot, &checksum);"
    "    (void)EthernetPacketTxChecksum(slot, &checksum);
    fillChecksum = false;"
    "checksum field outside one byte accepted"
    "transfer.c"
    "        if ((uint32_t)checksum.Start + checksum.Offset > E1000E_CONTEXT_FIELD_MAX) {"
    "        if (0) {"
    "largest checksum field refused"
    "transfer.c"
    "checksum.Offset > E1000E_CONTEXT_FIELD_MAX"
    "checksum.Offset >= E1000E_CONTEXT_FIELD_MAX"
    "only the checksum offset limited"
    "transfer.c"
    "        if ((uint32_t)checksum.Start + checksum.Offset > E"
    "        if (checksum.Offset > E"
    "wrong error for a request the card cannot serve"
    "transfer.c"
    "            return OS_ENOTSUPPORTED;"
    "            return OS_EINVALPARAMS;"
    "checksum frame padded by the driver"
    "transfer.c"
    "        minimum = E1000E_TX_CARD_PADDING_MIN;"
    "        minimum = ETHERNET_MIN_FRAME_SIZE;"
    "checksum frame too short for the card"
    "transfer.h"
    "#define E1000E_TX_CARD_PADDING_MIN 17U"
    "#define E1000E_TX_CARD_PADDING_MIN 16U"
    "room for the context not checked"
    "transfer.c"
    "        needed = 2;"
    "        needed = 1;"
    "context not written"
    "transfer.c"
    "        __PostChecksumContext(controller, &checksum);"
    "        (void)&__PostChecksumContext;"
    "context written before the DMA range is open"
    "transfer.c"
    "    status = EthernetPacketBeginDma(slot, 0, length, &address);"
    "    if (fillChecksum) {
        __PostChecksumContext(controller, &checksum);
        fillChecksum = false;
    }
    status = EthernetPacketBeginDma(slot, 0, length, &address);"
    "wrong start of the checksum"
    "registers.h"
    "#define E1000E_CONTEXT_START_SHIFT 32U"
    "#define E1000E_CONTEXT_START_SHIFT 0U"
    "field offset not counted from the frame"
    "transfer.c"
    "((uint64_t)checksum->Start + checksum->Offset)"
    "((uint64_t)checksum->Offset)"
    "packet type swapped"
    "transfer.c"
    "(checksum->Udp ? 0 : E1000E_CONTEXT_TCP)"
    "(checksum->Udp ? E1000E_CONTEXT_TCP : 0)"
    "status report asked for a context"
    "transfer.c"
    "    descriptor->Command = E1000E_TX_DEXT | ("
    "    descriptor->Command = E1000E_TX_DEXT | E1000E_TX_RS | ("
    "old status kept in a context"
    "transfer.c"
    "E1000E_CONTEXT_TCP);
    descriptor->Status = 0;
"
    "E1000E_CONTEXT_TCP);
"
    "checksum frame in the legacy format"
    "transfer.c"
    "        descriptor->Command |= E1000E_TX_DEXT | E1000E_TX_DATA;
"
    ""
    "checksum not asked for"
    "transfer.c"
    "        descriptor->Status = E1000E_TX_TXSM;
"
    ""
    "checksum frame completed before it is sent"
    "transfer.c"
    "            last++;
        }"
    "            transmit->Consumer = ++last;
        }"
    "context taken for a frame"
    "transfer.c"
    "        if (transmit->Slots[last % E1000E_TX_COUNT] == NULL) {"
    "        if (0) {"
    "context not freed with its frame"
    "transfer.c"
    "        transmit->Consumer = last + 1;"
    "        transmit->Consumer++;"
    "stall clock not started by a checksum frame"
    "transfer.c"
    "    if (transmit->Producer == transmit->Consumer) {"
    "    if (transmit->Producer == transmit->Consumer && !fillChecksum) {"
    "ignored checksum bits used"
    "transfer.c"
    "    if ((descriptorStatus & E1000E_RX_IXSM) || ("
    "    if (("
    "wrong checksum reported as verified"
    "registers.h"
    "#define E1000E_RX_CHECKSUM_ERRORS 0x60U"
    "#define E1000E_RX_CHECKSUM_ERRORS 0x40U"
    "wrong IPv4 header reported as verified"
    "registers.h"
    "#define E1000E_RX_CHECKSUM_ERRORS 0x60U"
    "#define E1000E_RX_CHECKSUM_ERRORS 0x20U"
    "unchecked frame reported as verified"
    "transfer.c"
    "    if (descriptorStatus & (E1000E_RX_TCPCS | E1000E_RX_UDPCS)) {"
    "    if (1) {"
    "TCP result not used"
    "transfer.c"
    "E1000E_RX_TCPCS | E1000E_RX_UDPCS"
    "E1000E_RX_UDPCS"
    "UDP result not used"
    "transfer.c"
    "E1000E_RX_TCPCS | E1000E_RX_UDPCS"
    "E1000E_RX_TCPCS"
    "result reported as a sum"
    "transfer.c"
    "CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED"
    "CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE"
    "frame with a wrong checksum dropped"
    "registers.h"
    "#define E1000E_RX_FRAME_ERRORS 0x97U"
    "#define E1000E_RX_FRAME_ERRORS 0xF7U"
    "wrong feature logged for sending"
    "queues.c"
    "EthernetFeatureEnabled(device, CTT_NETADAPTER_FEATURE_TX_CHECKSUM)"
    "EthernetFeatureEnabled(device, CTT_NETADAPTER_FEATURE_RX_CHECKSUM)"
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
    "TX checksums not offered"
    "controller.c"
    "    .Features = CTT_NETADAPTER_FEATURE_TX_CHECKSUM | CTT_NETADAPTER_FEATURE_RX_CHECKSUM
"
    "    .Features = CTT_NETADAPTER_FEATURE_RX_CHECKSUM
"
    "RX checksums not offered"
    "controller.c"
    "    .Features = CTT_NETADAPTER_FEATURE_TX_CHECKSUM | CTT_NETADAPTER_FEATURE_RX_CHECKSUM
"
    "    .Features = CTT_NETADAPTER_FEATURE_TX_CHECKSUM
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
    "    status = E1000eInterruptEnableCauses(controller);
    if (status != OS_EOK) {"
    "    status = OS_EOK;
    if (status != OS_EOK) {"
    "failed enable of the causes at the start ignored"
    "queues.c"
    "    status = E1000eInterruptEnableCauses(controller);
    if (status != OS_EOK) {"
    "    status = E1000eInterruptEnableCauses(controller);
    if (0) {"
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
    # The I217, I218 and I219.
    "wrong CTRL_LANPHYPC_OVERRIDE"
    "registers.h"
    "#define E1000E_CTRL_LANPHYPC_OVERRIDE (1U << 16)"
    "#define E1000E_CTRL_LANPHYPC_OVERRIDE (1U << 15)"
    "wrong CTRL_LANPHYPC_VALUE"
    "registers.h"
    "#define E1000E_CTRL_LANPHYPC_VALUE    (1U << 17)"
    "#define E1000E_CTRL_LANPHYPC_VALUE    (1U << 18)"
    "wrong CTRL_MEHE"
    "registers.h"
    "#define E1000E_CTRL_MEHE              (1U << 19)"
    "#define E1000E_CTRL_MEHE              (1U << 18)"
    "wrong CTRL_PHY_RST"
    "registers.h"
    "#define E1000E_CTRL_PHY_RST           (1U << 31)"
    "#define E1000E_CTRL_PHY_RST           (1U << 30)"
    "wrong STATUS_LAN_INIT_DONE"
    "registers.h"
    "#define E1000E_STATUS_LAN_INIT_DONE (1U << 9)"
    "#define E1000E_STATUS_LAN_INIT_DONE (1U << 8)"
    "wrong STATUS_PHYRA"
    "registers.h"
    "#define E1000E_STATUS_PHYRA         (1U << 10)"
    "#define E1000E_STATUS_PHYRA         (1U << 11)"
    "wrong STATUS_PCIM_STATE"
    "registers.h"
    "#define E1000E_STATUS_PCIM_STATE    (1U << 30)"
    "#define E1000E_STATUS_PCIM_STATE    (1U << 29)"
    "wrong CTRL_EXT_LPCD"
    "registers.h"
    "#define E1000E_CTRL_EXT_LPCD        (1U << 2)"
    "#define E1000E_CTRL_EXT_LPCD        (1U << 3)"
    "wrong CTRL_EXT_FORCE_SMBUS"
    "registers.h"
    "#define E1000E_CTRL_EXT_FORCE_SMBUS (1U << 11)"
    "#define E1000E_CTRL_EXT_FORCE_SMBUS (1U << 12)"
    "wrong CTRL_EXT_RO_DIS"
    "registers.h"
    "#define E1000E_CTRL_EXT_RO_DIS      (1U << 17)"
    "#define E1000E_CTRL_EXT_RO_DIS      (1U << 16)"
    "wrong CTRL_EXT_PHYPDEN"
    "registers.h"
    "#define E1000E_CTRL_EXT_PHYPDEN     (1U << 20)"
    "#define E1000E_CTRL_EXT_PHYPDEN     (1U << 19)"
    "wrong ICR_ECCER"
    "registers.h"
    "#define E1000E_ICR_ECCER        (1U << 22)"
    "#define E1000E_ICR_ECCER        (1U << 21)"
    "wrong EXTCNF_CTRL_GATE_PHY_CFG"
    "registers.h"
    "#define E1000E_EXTCNF_CTRL_GATE_PHY_CFG (1U << 7)"
    "#define E1000E_EXTCNF_CTRL_GATE_PHY_CFG (1U << 6)"
    "wrong TCTL_MULR"
    "registers.h"
    "#define E1000E_TCTL_MULR       (1U << 28)"
    "#define E1000E_TCTL_MULR       (1U << 27)"
    "wrong TXDCTL_PREFETCH_31"
    "registers.h"
    "#define E1000E_TXDCTL_PREFETCH_31  31U"
    "#define E1000E_TXDCTL_PREFETCH_31  15U"
    "wrong TXDCTL_PTHRESH_MASK"
    "registers.h"
    "#define E1000E_TXDCTL_PTHRESH_MASK 0x3FU"
    "#define E1000E_TXDCTL_PTHRESH_MASK 0x1FU"
    "wrong TARC1"
    "registers.h"
    "#define E1000E_TARC1             0x3940U"
    "#define E1000E_TARC1             0x3944U"
    "wrong GCR_NO_SNOOP_MASK"
    "registers.h"
    "#define E1000E_GCR_NO_SNOOP_MASK  0x3FU"
    "#define E1000E_GCR_NO_SNOOP_MASK  0x1FU"
    "wrong STRAP"
    "registers.h"
    "#define E1000E_STRAP                     0x000CU"
    "#define E1000E_STRAP                     0x0008U"
    "wrong STRAP_SMBUS_ADDRESS_SHIFT"
    "registers.h"
    "#define E1000E_STRAP_SMBUS_ADDRESS_SHIFT 17U"
    "#define E1000E_STRAP_SMBUS_ADDRESS_SHIFT 16U"
    "wrong STRAP_SMBUS_SPEED_SHIFT"
    "registers.h"
    "#define E1000E_STRAP_SMBUS_SPEED_SHIFT   12U"
    "#define E1000E_STRAP_SMBUS_SPEED_SHIFT   13U"
    "wrong FEXTNVM6"
    "registers.h"
    "#define E1000E_FEXTNVM6             0x0010U"
    "#define E1000E_FEXTNVM6             0x0014U"
    "wrong FEXTNVM6_REQ_PLL_CLK"
    "registers.h"
    "#define E1000E_FEXTNVM6_REQ_PLL_CLK (1U << 8)"
    "#define E1000E_FEXTNVM6_REQ_PLL_CLK (1U << 7)"
    "wrong FEXTNVM6_K1_ENTRY"
    "registers.h"
    "#define E1000E_FEXTNVM6_K1_ENTRY    (1U << 9)"
    "#define E1000E_FEXTNVM6_K1_ENTRY    (1U << 10)"
    "wrong FEXTNVM6_K1_OFF"
    "registers.h"
    "#define E1000E_FEXTNVM6_K1_OFF      (1U << 31)"
    "#define E1000E_FEXTNVM6_K1_OFF      (1U << 30)"
    "wrong FEXTNVM4"
    "registers.h"
    "#define E1000E_FEXTNVM4             0x0024U"
    "#define E1000E_FEXTNVM4             0x0028U"
    "wrong FEXTNVM4_BEACON_8_US"
    "registers.h"
    "#define E1000E_FEXTNVM4_BEACON_8_US 0x7U"
    "#define E1000E_FEXTNVM4_BEACON_8_US 0x3U"
    "wrong FEXTNVM"
    "registers.h"
    "#define E1000E_FEXTNVM           0x0028U"
    "#define E1000E_FEXTNVM           0x002CU"
    "wrong FEXTNVM_SW_CONFIG"
    "registers.h"
    "#define E1000E_FEXTNVM_SW_CONFIG (1U << 27)"
    "#define E1000E_FEXTNVM_SW_CONFIG (1U << 0)"
    "wrong KMRNCTRLSTA"
    "registers.h"
    "#define E1000E_KMRNCTRLSTA              0x0034U"
    "#define E1000E_KMRNCTRLSTA              0x0038U"
    "wrong KMRNCTRLSTA_READ"
    "registers.h"
    "#define E1000E_KMRNCTRLSTA_READ         (1U << 21)"
    "#define E1000E_KMRNCTRLSTA_READ         (1U << 20)"
    "wrong FEXTNVM3"
    "registers.h"
    "#define E1000E_FEXTNVM3                0x003CU"
    "#define E1000E_FEXTNVM3                0x0038U"
    "wrong FEXTNVM3_PHY_TIME_50_MS"
    "registers.h"
    "#define E1000E_FEXTNVM3_PHY_TIME_50_MS (2U << 26)"
    "#define E1000E_FEXTNVM3_PHY_TIME_50_MS (1U << 26)"
    "wrong FEXTNVM7"
    "registers.h"
    "#define E1000E_FEXTNVM7                   0x00E4U"
    "#define E1000E_FEXTNVM7                   0x00E0U"
    "wrong FEXTNVM7_SIDE_CLK_UNGATE"
    "registers.h"
    "#define E1000E_FEXTNVM7_SIDE_CLK_UNGATE   (1U << 2)"
    "#define E1000E_FEXTNVM7_SIDE_CLK_UNGATE   (1U << 3)"
    "wrong FEXTNVM7_DISABLE_SMB_PERST"
    "registers.h"
    "#define E1000E_FEXTNVM7_DISABLE_SMB_PERST (1U << 5)"
    "#define E1000E_FEXTNVM7_DISABLE_SMB_PERST (1U << 4)"
    "wrong TIPG"
    "registers.h"
    "#define E1000E_TIPG           0x0410U"
    "#define E1000E_TIPG           0x0414U"
    "wrong TIPG_IPGT_MASK"
    "registers.h"
    "#define E1000E_TIPG_IPGT_MASK 0x3FFU"
    "#define E1000E_TIPG_IPGT_MASK 0x3FU"
    "wrong LEDCTL"
    "registers.h"
    "#define E1000E_LEDCTL 0x0E00U"
    "#define E1000E_LEDCTL 0x0E04U"
    "wrong EXTCNF_SIZE"
    "registers.h"
    "#define E1000E_EXTCNF_SIZE             0x0F08U"
    "#define E1000E_EXTCNF_SIZE             0x0F0CU"
    "wrong EXTCNF_SIZE_LENGTH_MASK"
    "registers.h"
    "#define E1000E_EXTCNF_SIZE_LENGTH_MASK (0xFFU << 16)"
    "#define E1000E_EXTCNF_SIZE_LENGTH_MASK 0xFFFFFFFFU"
    "wrong PHY_CTRL"
    "registers.h"
    "#define E1000E_PHY_CTRL             0x0F10U"
    "#define E1000E_PHY_CTRL             0x0F14U"
    "wrong PHY_CTRL_D0A_LPLU"
    "registers.h"
    "#define E1000E_PHY_CTRL_D0A_LPLU    (1U << 1)"
    "#define E1000E_PHY_CTRL_D0A_LPLU    (1U << 2)"
    "wrong PHY_CTRL_GBE_DISABLE"
    "registers.h"
    "#define E1000E_PHY_CTRL_GBE_DISABLE (1U << 6)"
    "#define E1000E_PHY_CTRL_GBE_DISABLE (1U << 3)"
    "wrong PCIEANACFG"
    "registers.h"
    "#define E1000E_PCIEANACFG 0x0F18U"
    "#define E1000E_PCIEANACFG 0x0F1CU"
    "wrong IOSFPC"
    "registers.h"
    "#define E1000E_IOSFPC       0x0F28U"
    "#define E1000E_IOSFPC       0x0F2CU"
    "wrong PBA"
    "registers.h"
    "#define E1000E_PBA       0x1000U"
    "#define E1000E_PBA       0x1008U"
    "wrong PBA_RX_26"
    "registers.h"
    "#define E1000E_PBA_RX_26 26U"
    "#define E1000E_PBA_RX_26 32U"
    "wrong PBECCSTS"
    "registers.h"
    "#define E1000E_PBECCSTS                   0x100CU"
    "#define E1000E_PBECCSTS                   0x1010U"
    "wrong PBECCSTS_UNCORRECTED_SHIFT"
    "registers.h"
    "#define E1000E_PBECCSTS_UNCORRECTED_SHIFT 8U"
    "#define E1000E_PBECCSTS_UNCORRECTED_SHIFT 0U"
    "wrong PBECCSTS_ENABLE"
    "registers.h"
    "#define E1000E_PBECCSTS_ENABLE            (1U << 16)"
    "#define E1000E_PBECCSTS_ENABLE            (1U << 17)"
    "wrong RXDCTL"
    "registers.h"
    "#define E1000E_RXDCTL          0x2828U"
    "#define E1000E_RXDCTL          0x282CU"
    "wrong RXDCTL_LOW_BITS"
    "registers.h"
    "#define E1000E_RXDCTL_LOW_BITS 0x3FFFU"
    "#define E1000E_RXDCTL_LOW_BITS 0x1FFFU"
    "wrong KABGTXD"
    "registers.h"
    "#define E1000E_KABGTXD      0x3004U"
    "#define E1000E_KABGTXD      0x3008U"
    "wrong KABGTXD_BIAS"
    "registers.h"
    "#define E1000E_KABGTXD_BIAS 0x00050000U"
    "#define E1000E_KABGTXD_BIAS 0x00010000U"
    "wrong RFCTL"
    "registers.h"
    "#define E1000E_RFCTL          0x5008U"
    "#define E1000E_RFCTL          0x500CU"
    "wrong RFCTL_NFSW_DIS"
    "registers.h"
    "#define E1000E_RFCTL_NFSW_DIS (1U << 6)"
    "#define E1000E_RFCTL_NFSW_DIS (1U << 5)"
    "wrong H2ME"
    "registers.h"
    "#define E1000E_H2ME         0x5B50U"
    "#define E1000E_H2ME         0x5B58U"
    "wrong H2ME_ULP"
    "registers.h"
    "#define E1000E_H2ME_ULP     (1U << 11)"
    "#define E1000E_H2ME_ULP     (1U << 10)"
    "wrong H2ME_ENFORCE"
    "registers.h"
    "#define E1000E_H2ME_ENFORCE (1U << 12)"
    "#define E1000E_H2ME_ENFORCE (1U << 13)"
    "wrong FWSM"
    "registers.h"
    "#define E1000E_FWSM              0x5B54U"
    "#define E1000E_FWSM              0x5B58U"
    "wrong FWSM_PHY_RESET_OK"
    "registers.h"
    "#define E1000E_FWSM_PHY_RESET_OK (1U << 6)"
    "#define E1000E_FWSM_PHY_RESET_OK (1U << 5)"
    "wrong FWSM_ULP_CFG_DONE"
    "registers.h"
    "#define E1000E_FWSM_ULP_CFG_DONE (1U << 10)"
    "#define E1000E_FWSM_ULP_CFG_DONE (1U << 11)"
    "wrong FWSM_FW_VALID"
    "registers.h"
    "#define E1000E_FWSM_FW_VALID     (1U << 15)"
    "#define E1000E_FWSM_FW_VALID     (1U << 14)"
    "wrong FEXTNVM9"
    "registers.h"
    "#define E1000E_FEXTNVM9             0x5BB4U"
    "#define E1000E_FEXTNVM9             0x5BB0U"
    "wrong FEXTNVM11"
    "registers.h"
    "#define E1000E_FEXTNVM11                  0x5BBCU"
    "#define E1000E_FEXTNVM11                  0x5BB8U"
    "wrong FEXTNVM11_DISABLE_MULR_FIX"
    "registers.h"
    "#define E1000E_FEXTNVM11_DISABLE_MULR_FIX (1U << 13)"
    "#define E1000E_FEXTNVM11_DISABLE_MULR_FIX (1U << 12)"
    "wrong FFLT_DBG"
    "registers.h"
    "#define E1000E_FFLT_DBG              0x5F04U"
    "#define E1000E_FFLT_DBG              0x5F08U"
    "wrong FFLT_DBG_DMA_CLOCK_ON"
    "registers.h"
    "#define E1000E_FFLT_DBG_DMA_CLOCK_ON (1U << 12)"
    "#define E1000E_FFLT_DBG_DMA_CLOCK_ON (1U << 11)"
    "wrong PHY ADDRESS"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_ADDRESS       2U"
    "#define E1000E_PCH_PHY_ADDRESS       1U"
    "wrong PHY ID"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_ID            0x015400A0U"
    "#define E1000E_PCH_PHY_ID            0x01540090U"
    "wrong PHY ID_MASK"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_ID_MASK       0xFFFFFFF0U"
    "#define E1000E_PCH_PHY_ID_MASK       0xFFFFFFFFU"
    "wrong PHY COPPER"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_COPPER           E1000E_PCH_PHY_REGISTER(0U, 22U)"
    "#define E1000E_PCH_PHY_COPPER           E1000E_PCH_PHY_REGISTER(0U, 23U)"
    "wrong PHY COPPER_CARRIER"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_COPPER_CARRIER   (1U << 15)"
    "#define E1000E_PCH_PHY_COPPER_CARRIER   (1U << 14)"
    "wrong PHY COPPER_DOWNSHIFT"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_COPPER_DOWNSHIFT (3U << 10)"
    "#define E1000E_PCH_PHY_COPPER_DOWNSHIFT (1U << 10)"
    "wrong PHY CROSSOVER_AUTO"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_CROSSOVER_AUTO 0x0400U"
    "#define E1000E_PCH_PHY_CROSSOVER_AUTO 0x0200U"
    "wrong PHY CROSSOVER_MASK"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_CROSSOVER_MASK 0x0600U"
    "#define E1000E_PCH_PHY_CROSSOVER_MASK 0x0400U"
    "wrong PHY SMBUS_ADDRESS_MASK"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_SMBUS_ADDRESS_MASK       0x007FU"
    "#define E1000E_PCH_PHY_SMBUS_ADDRESS_MASK       0x003FU"
    "wrong PHY SMBUS_ADDRESS_VALID"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_SMBUS_ADDRESS_VALID      0x0080U"
    "#define E1000E_PCH_PHY_SMBUS_ADDRESS_VALID      0x0000U"
    "wrong PHY SMBUS_ADDRESS_CHECK"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_SMBUS_ADDRESS_CHECK      0x0200U"
    "#define E1000E_PCH_PHY_SMBUS_ADDRESS_CHECK      0x0400U"
    "wrong PHY SMBUS_ADDRESS_SPEED_HIGH"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_SMBUS_ADDRESS_SPEED_HIGH 0x1000U"
    "#define E1000E_PCH_PHY_SMBUS_ADDRESS_SPEED_HIGH 0x0800U"
    "wrong PHY LEDS"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_LEDS E1000E_PCH_PHY_REGISTER(768U, 30U)"
    "#define E1000E_PCH_PHY_LEDS E1000E_PCH_PHY_REGISTER(768U, 29U)"
    "wrong PHY POWER"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_POWER            E1000E_PCH_PHY_REGISTER(768U, 25U)"
    "#define E1000E_PCH_PHY_POWER            E1000E_PCH_PHY_REGISTER(768U, 24U)"
    "wrong PHY POWER_LOW_SPEED"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_POWER_LOW_SPEED  0x0004U"
    "#define E1000E_PCH_PHY_POWER_LOW_SPEED  0x0002U"
    "wrong PHY POWER_NO_GIGABIT"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_POWER_NO_GIGABIT 0x0040U"
    "#define E1000E_PCH_PHY_POWER_NO_GIGABIT 0x0008U"
    "wrong PHY POWER_RESTART"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_POWER_RESTART    0x0400U"
    "#define E1000E_PCH_PHY_POWER_RESTART    0x0200U"
    "wrong PHY MDIO_MODE_SLOW"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_MDIO_MODE_SLOW 0x0400U"
    "#define E1000E_PCH_PHY_MDIO_MODE_SLOW 0x0800U"
    "wrong PHY PORT_HOST_WAKE"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_PORT_HOST_WAKE 0x0010U"
    "#define E1000E_PCH_PHY_PORT_HOST_WAKE 0x0020U"
    "wrong PHY SMBUS"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_SMBUS       E1000E_PCH_PHY_REGISTER(769U, 23U)"
    "#define E1000E_PCH_PHY_SMBUS       E1000E_PCH_PHY_REGISTER(769U, 24U)"
    "wrong PHY LINK_POWER"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_LINK_POWER               E1000E_PCH_PHY_REGISTER(770U, 17U)"
    "#define E1000E_PCH_PHY_LINK_POWER               E1000E_PCH_PHY_REGISTER(770U, 19U)"
    "wrong PHY LINK_POWER_CLOCK_REQUEST"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_LINK_POWER_CLOCK_REQUEST 0x0200U"
    "#define E1000E_PCH_PHY_LINK_POWER_CLOCK_REQUEST 0x0100U"
    "wrong PHY LINK_POWER_K1"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_LINK_POWER_K1            0x4000U"
    "#define E1000E_PCH_PHY_LINK_POWER_K1            0x2000U"
    "wrong PHY INBAND_TIMEOUT_MASK"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_INBAND_TIMEOUT_MASK  0x3F00U"
    "#define E1000E_PCH_PHY_INBAND_TIMEOUT_MASK  0x1F00U"
    "wrong PHY CLOCK_GATE_MASK"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_CLOCK_GATE_MASK 0x07FFU"
    "#define E1000E_PCH_PHY_CLOCK_GATE_MASK 0x03FFU"
    "wrong PHY CLOCK_GATE"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_CLOCK_GATE      E1000E_PCH_PHY_REGISTER(772U, 28U)"
    "#define E1000E_PCH_PHY_CLOCK_GATE      E1000E_PCH_PHY_REGISTER(772U, 29U)"
    "wrong PHY TX_GAP_MASK"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_TX_GAP_MASK  0x0FFCU"
    "#define E1000E_PCH_PHY_TX_GAP_MASK  0x0FF0U"
    "wrong PHY ULP_MODE_BITS"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_ULP_MODE_BITS 0x1D74U"
    "#define E1000E_PCH_PHY_ULP_MODE_BITS 0x1D64U"
    "wrong PHY EMI_RECEIVE"
    "family-pch-phy.h"
    "#define E1000E_PCH_PHY_EMI_RECEIVE 0xB20CU"
    "#define E1000E_PCH_PHY_EMI_RECEIVE 0x3412U"
    "I218 with the wrong generation"
    "family.c"
    "    { 0x15A2, &g_e1000eFamilyLptLp },"
    "    { 0x15A2, &g_e1000eFamilyLpt },"
    "one I219 missing in the table"
    "family.c"
    "    { 0x57B9, &g_e1000eFamilyMtp },    // I219-LM (29)
"
    ""
    "one I219 missing in the manifest"
    "e1000e.yaml"
    "      - 0x0d55
"
    ""
    "generations swapped"
    "family-pch.c"
    "\"I219 (Tiger Point)\", E1000E_GENERATION_TGP"
    "\"I219 (Tiger Point)\", E1000E_GENERATION_CNP"
    "Alder Point record of another generation"
    "family-pch.c"
    "\"I219 (Alder Point)\", E1000E_GENERATION_ADP"
    "\"I219 (Alder Point)\", E1000E_GENERATION_SPT"
    "multicast filter of the 82574L written"
    "family-pch.c"
    "#define E1000E_PCH_MULTICAST_COUNT 32U"
    "#define E1000E_PCH_MULTICAST_COUNT 128U"
    "memory error cause not enabled"
    "family-pch.c"
    "        .ExtraCauses = E1000E_ICR_ECCER,                  \\
"
    "        .ExtraCauses = 0,                  \\
"
    "causes of the family not enabled"
    "interrupt.c"
    "E1000E_INTERRUPT_CAUSES | controller->Family->ExtraCauses"
    "E1000E_INTERRUPT_CAUSES"
    "memory error cause taken for the 82574L"
    "family-82574.c"
    "    (void)causes;
    return OS_EOK;"
    "    return (causes & E1000E_ICR_ECCER) ? OS_EDEVFAULT : OS_EOK;"
    "PHY not prepared"
    "controller.c"
    "    status = controller->Family->PreparePhy(controller);"
    "    status = OS_EOK;"
    "failed PHY preparation ignored"
    "controller.c"
    "    status = controller->Family->PreparePhy(controller);
    if (status != OS_EOK) {"
    "    status = controller->Family->PreparePhy(controller);
    if (0) {"
    "no preparation of the reset"
    "mac.c"
    "    status = controller->Family->PrepareReset(controller);"
    "    status = OS_EOK;"
    "failed preparation of the reset ignored"
    "mac.c"
    "    status = controller->Family->PrepareReset(controller);
    if (status != OS_EOK) {"
    "    status = controller->Family->PrepareReset(controller);
    if (0) {"
    "PHY not set up for a run"
    "queues.c"
    "    status = controller->Family->RestartPhy(controller);
    if (status != OS_EOK) {"
    "    status = OS_EOK;
    if (status != OS_EOK) {"
    "failed PHY setup of a run ignored"
    "queues.c"
    "    status = controller->Family->RestartPhy(controller);
    if (status != OS_EOK) {"
    "    status = controller->Family->RestartPhy(controller);
    if (0) {"
    "PHY not set up after the stop"
    "queues.c"
    "            status = controller->Family->RestartPhy(controller);
        }"
    "        }"
    "causes of the family not checked"
    "process.c"
    "        status = controller->Family->CheckCauses(controller, causes);"
    "        status = OS_EOK;"
    "memory error does not fault the session"
    "process.c"
    "            EthernetFault(&controller->Adapter, status);
            return;"
    "            return;"
    "rings emptied after a memory error"
    "process.c"
    "            EthernetFault(&controller->Adapter, status);
            return;"
    "            EthernetPoll(&controller->Adapter);
            EthernetFault(&controller->Adapter, status);
            return;"
    "causes on again after a memory error"
    "process.c"
    "            EthernetFault(&controller->Adapter, status);
            return;"
    "            EthernetFault(&controller->Adapter, status);"
    "lost card taken for a memory error"
    "process.c"
    "    if (controller->Link.State != E1000E_LINK_LOST) {
        status"
    "    if (1) {
        status"
    "reset keeps the link known"
    "link.c"
    "        controller->Link.State = E1000E_LINK_UNREAD;
        controller->Link.NextPoll = 0;"
    "        controller->Link.NextPoll = 0;"
    "link read late after a reset"
    "link.c"
    "        controller->Link.State = E1000E_LINK_UNREAD;
        controller->Link.NextPoll = 0;"
    "        controller->Link.State = E1000E_LINK_UNREAD;"
    "expected PHY failure logged"
    "mdio.c"
    "    if (value & E1000E_MDIC_ERROR) {
        if (errors == E1000E_MDIO_ERRORS_LOGGED) {"
    "    if (value & E1000E_MDIC_ERROR) {
        if (1) {"
    "untested chip not named"
    "family-pch-phy.c"
    "    WARNING(\"e1000e %u: the driver has not been tested on hardware with an %s yet\",
        deviceId, controller->Family->Name);
"
    ""
    "card may write PHY settings"
    "family-pch-phy.c"
    "    status = E1000eMacModify(controller, E1000E_EXTCNF_CTRL, 0, E1000E_EXTCNF_CTRL_GATE_PHY_CFG);"
    "    status = OS_EOK;"
    "ultra low power state kept"
    "family-pch-phy.c"
    "        status = __EndUltraLowPower(controller);"
    "        status = OS_EOK;"
    "ultra low power steps on the I217"
    "family-pch-phy.c"
    "Generation >= E1000E_GENERATION_LPT_LP"
    "Generation >= E1000E_GENERATION_LPT"
    "ultra low power steps not on the I218"
    "family-pch-phy.c"
    "Generation >= E1000E_GENERATION_LPT_LP"
    "Generation > E1000E_GENERATION_LPT_LP"
    "failed ultra low power steps end the creation"
    "family-pch-phy.c"
    "turning the ultra low power state of the PHY off failed: %u\", deviceId, status);"
    "turning the ultra low power state of the PHY off failed: %u\", deviceId, status);
            return status;"
    "driver wakes the PHY while the ME runs"
    "family-pch-phy.c"
    "    if (__IsFirmwareRunning(controller)) {
        return __EndUltraLowPowerByFirmware(controller);
    }"
    "    (void)__EndUltraLowPowerByFirmware;"
    "power cycle although the ME forbids it"
    "family-pch-phy.c"
    "    // not check here whether the ME allows that.
    status = E1000ePchPhyCheckReset(controller);"
    "    // not check here whether the ME allows that.
    status = OS_EOK;"
    "ME not waited for"
    "family-pch-phy.c"
    "    while (__ReadState(controller) & E1000E_FWSM_ULP_CFG_DONE) {"
    "    while (0) {"
    "ME waited for too long"
    "family-pch-phy.c"
    "#define E1000E_PCH_ULP_TIMEOUT_US 2500000U"
    "#define E1000E_PCH_ULP_TIMEOUT_US 3500000U"
    "slow ME not named"
    "family-pch-phy.c"
    "    if (waited > E1000E_PCH_ULP_SLOW_US) {"
    "    if (0) {"
    "ME request not ended"
    "family-pch-phy.c"
    "    return E1000eMacModify(controller, E1000E_H2ME, E1000E_H2ME_ENFORCE, 0);"
    "    return OS_EOK;"
    "no second try over the SMBus"
    "family-pch-phy.c"
    "    if (status == OS_EOK) {
        return OS_EOK;
    }

    status = __UseSmbus(controller);"
    "    if (1) {
        return status;
    }

    status = __UseSmbus(controller);"
    "K1 not turned on again"
    "family-pch-phy.c"
    "    status = E1000ePchPhyModify(controller, E1000E_PCH_PHY_LINK_POWER, 0, E1000E_PCH_PHY_LINK_POWER_K1);"
    "    status = OS_EOK;"
    "ultra low power settings not started"
    "family-pch-phy.c"
    "value | E1000E_PCH_PHY_ULP_START"
    "value"
    "ultra low power settings not written first"
    "family-pch-phy.c"
    "    status = E1000ePchPhyWrite(controller, E1000E_PCH_PHY_ULP, value);"
    "    status = OS_EOK;"
    "SMBus kept after PCIe resets"
    "family-pch-phy.c"
    "    return E1000eMacModify(controller, E1000E_FEXTNVM7, E1000E_FEXTNVM7_DISABLE_SMB_PERST, 0);"
    "    return OS_EOK;"
    "no PHY reset after the ultra low power state"
    "family-pch-phy.c"
    "    resetStatus = __ResetPhy(controller);"
    "    resetStatus = OS_EOK;"
    "power pin not taken over at off"
    "family-pch-phy.c"
    "    control &= ~E1000E_CTRL_LANPHYPC_VALUE;
"
    "    control |= E1000E_CTRL_LANPHYPC_VALUE;
"
    "power off too short"
    "family-pch-phy.c"
    "    status = E1000eWaitUs(E1000E_PCH_POWER_OFF_US);"
    "    status = OS_EOK;"
    "power pin not given back"
    "family-pch-phy.c"
    "    status = E1000eMacWrite(controller, E1000E_CTRL, control & ~E1000E_CTRL_LANPHYPC_OVERRIDE);"
    "    status = OS_EOK;"
    "PHY time not set before the power cycle"
    "family-pch-phy.c"
    "        E1000E_FEXTNVM3_PHY_TIME_MASK, E1000E_FEXTNVM3_PHY_TIME_50_MS);"
    "        0, 0);"
    "end of the power cycle not waited for"
    "family-pch-phy.c"
    "waited < E1000E_PCH_POWER_CYCLE_TIMEOUT_US);"
    "waited < E1000E_PCH_POWER_CYCLE_STEP_US);"
    "no time after the power cycle"
    "family-pch-phy.c"
    "    return E1000eWaitUs(E1000E_PCH_POWER_CYCLE_AFTER_US);"
    "    return OS_EOK;"
    "SMBus not tried"
    "family-pch-phy.c"
    "    status = __UseSmbus(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000eWaitUs(E1000E_PCH_SMBUS_WAIT_US);
    if (status != OS_EOK) {
        return status;
    }
    if (__TryPhy"
    "    status = OS_EOK;
    if (status != OS_EOK) {
        return status;
    }
    status = E1000eWaitUs(E1000E_PCH_SMBUS_WAIT_US);
    if (status != OS_EOK) {
        return status;
    }
    if (__TryPhy"
    "power cycle to reach the PHY although forbidden"
    "family-pch-phy.c"
    "    // The power cycle resets the PHY too, so the ME must allow it.
    status = __RequireReset(controller);"
    "    // The power cycle resets the PHY too, so the ME must allow it.
    status = OS_EOK;"
    "MAC left on the SMBus after the power cycle"
    "family-pch-phy.c"
    "    // SMBus either.
    status = __UsePcie(controller);"
    "    // SMBus either.
    status = OS_EOK;"
    "PHY that does not answer accepted"
    "family-pch-phy.c"
    "    status = __TryPhy(controller, idOut);
    if (status != OS_EOK) {"
    "    status = __TryPhy(controller, idOut);
    status = OS_EOK;
    if (status != OS_EOK) {"
    "wires changed while the ME runs"
    "family-pch-phy.c"
    "    if (__IsFirmwareRunning(controller)) {
        return OS_EOK;
    }"
    ""
    "PHY left on the SMBus"
    "family-pch-phy.c"
    "        value &= (uint16_t)~E1000E_PCH_PHY_SMBUS_FORCE;
        (void)__Access"
    "        (void)__Access"
    "PHY not reset before it is used"
    "family-pch-phy.c"
    "    status = __ResetPhy(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __RequireReset(controller);"
    "    status = OS_EOK;
    if (status != OS_EOK) {
        return status;
    }
    status = __RequireReset(controller);"
    "forbidden PHY reset ignored"
    "family-pch-phy.c"
    "    // starts from a known state. The ME can take the PHY after the reset.
    status = __RequireReset(controller);"
    "    // starts from a known state. The ME can take the PHY after the reset.
    status = OS_EOK;"
    "PHY taken by the ME after its reset ignored"
    "family-pch-phy.c"
    "    status = __ResetPhy(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __RequireReset(controller);"
    "    status = __ResetPhy(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = OS_EOK;"
    "identifier not checked"
    "family-pch-phy.c"
    "    if ((id & E1000E_PCH_PHY_ID_MASK) != E1000E_PCH_PHY_ID) {"
    "    if (0) {"
    "slow mode not tried"
    "family-pch-phy.c"
    "        status = E1000ePchPhyModify(controller, E1000E_PCH_PHY_MDIO_MODE, 0, E1000E_PCH_PHY_MDIO_MODE_SLOW);"
    "        status = OS_EOK;"
    "slow mode always on"
    "family-pch-phy.c"
    "    if (id == 0) {"
    "    if (1) {"
    "missing identifier made up"
    "family-pch-phy.c"
    "        *idOut = (uint32_t)high << 16 | low;
        break;
    }
    return status;"
    "        *idOut = (uint32_t)high << 16 | low;
        break;
    }
    *idOut |= *idOut == 0 ? 0x015400A0U : 0;
    return status;"
    "all ones taken for an identifier"
    "family-pch-phy.c"
    "        if (status != OS_EOK || high == UINT16_MAX) {
            continue;
        }

        status = __Access(controller, __DIRECTION_READ, PHY_ID2, E1000E_MDIO_ERRORS_EXPECTED, &low);
        if (status != OS_EOK || low == UINT16_MAX) {"
    "        if (status != OS_EOK) {
            continue;
        }

        status = __Access(controller, __DIRECTION_READ, PHY_ID2, E1000E_MDIO_ERRORS_EXPECTED, &low);
        if (status != OS_EOK) {"
    "missing NVM settings not named"
    "family-pch-phy.c"
    "    if ((config & E1000E_FEXTNVM_SW_CONFIG) && (size & E1000E_EXTCNF_SIZE_LENGTH_MASK)) {"
    "    if ((config & size) && 0) {"
    "NVM settings always named"
    "family-pch-phy.c"
    "    if ((config & E1000E_FEXTNVM_SW_CONFIG) && (size & E1000E_EXTCNF_SIZE_LENGTH_MASK)) {"
    "    if ((config | size) || 1) {"
    "PHY not marked as prepared"
    "family-pch-phy.c"
    "    controller->PhyState = E1000E_PHY_PREPARED;
"
    ""
    "flag asked for while somebody has it"
    "family-pch-phy.c"
    "    status = __WaitForFlag(controller, 0, E1000E_PCH_FLAG_FREE_TIMEOUT_US);"
    "    status = OS_EOK;"
    "free flag waited for too long"
    "family-pch-phy.c"
    "#define E1000E_PCH_FLAG_FREE_TIMEOUT_US  100000U"
    "#define E1000E_PCH_FLAG_FREE_TIMEOUT_US  200000U"
    "granted flag waited for too short"
    "family-pch-phy.c"
    "#define E1000E_PCH_FLAG_GRANT_TIMEOUT_US 1000000U"
    "#define E1000E_PCH_FLAG_GRANT_TIMEOUT_US 900000U"
    "flag not waited for"
    "family-pch-phy.c"
    "        status = __WaitForFlag(controller, E1000E_EXTCNF_CTRL_SWFLAG, E1000E_PCH_FLAG_GRANT_TIMEOUT_US);"
    "        status = OS_EOK;"
    "request for the flag not taken back"
    "family-pch-phy.c"
    "        (void)E1000eMacModify(controller, E1000E_EXTCNF_CTRL, E1000E_EXTCNF_CTRL_SWFLAG, 0);
"
    ""
    "ME that keeps the flag not named"
    "family-pch-phy.c"
    "    ERROR(\"e1000e %u: the management engine did not let the driver use the PHY (%u)"
    "    TRACE(\"e1000e %u: the management engine did not let the driver use the PHY (%u)"
    "lost flag written"
    "family-pch-phy.c"
    "    if (!(value & E1000E_EXTCNF_CTRL_SWFLAG)) {"
    "    if (0) {"
    "PHY flag of a PCH card not given back"
    "family-pch-phy.c"
    "    return E1000eMacWrite(controller, E1000E_EXTCNF_CTRL, value & ~E1000E_EXTCNF_CTRL_SWFLAG);"
    "    return OS_EOK;"
    "error of the access lost"
    "family-pch-phy.c"
    "    return status != OS_EOK ? status : unlockStatus;"
    "    return unlockStatus;"
    "error of the unlock lost"
    "family-pch-phy.c"
    "    return status != OS_EOK ? status : unlockStatus;"
    "    (void)unlockStatus;
    return status;"
    "page not selected"
    "family-pch-phy.c"
    "    if (number > E1000E_PCH_PHY_LAST_UNPAGED) {"
    "    if (0) {"
    "page selected for the standard registers"
    "family-pch-phy.c"
    "    if (number > E1000E_PCH_PHY_LAST_UNPAGED) {"
    "    if (1) {"
    "page number not shifted"
    "family-pch-phy.c"
    "        select = (uint16_t)(page << E1000E_PCH_PHY_PAGE_SHIFT);"
    "        select = (uint16_t)page;"
    "page 768 selected as itself"
    "family-pch-phy.c"
    "    if (page == E1000E_PCH_PHY_HIGH_PAGE) {
        page = 0;
    }
"
    ""
    "one address for all pages"
    "family-pch-phy.c"
    "    if (page >= E1000E_PCH_PHY_HIGH_PAGE) {"
    "    if (page > E1000E_PCH_PHY_HIGH_PAGE) {"
    "page selected at the second address"
    "family-pch-phy.c"
    "            E1000E_PCH_PHY_HIGH_PAGE_ADDRESS,
            E1000E_PCH_PHY_PAGE_SELECT,"
    "            E1000E_PCH_PHY_ADDRESS,
            E1000E_PCH_PHY_PAGE_SELECT,"
    "failed page selection ignored"
    "family-pch-phy.c"
    "            &select
        );
        if (status != OS_EOK) {"
    "            &select
        );
        if (0) {"
    "no retries on Meteor Point"
    "family-pch-phy.c"
    "#define E1000E_PCH_MDIO_RETRIES       2U"
    "#define E1000E_PCH_MDIO_RETRIES       0U"
    "one retry too few"
    "family-pch-phy.c"
    "#define E1000E_PCH_MDIO_RETRIES       2U"
    "#define E1000E_PCH_MDIO_RETRIES       1U"
    "retries on older chips"
    "family-pch-phy.c"
    "Generation >= E1000E_GENERATION_MTP"
    "Generation >= E1000E_GENERATION_ADP"
    "no time between the retries"
    "family-pch-phy.c"
    "        status = E1000eWaitUs(E1000E_PCH_MDIO_RETRY_WAIT_US);"
    "        status = OS_EOK;"
    "first tries logged"
    "family-pch-phy.c"
    "        tryErrors = retries != 0 ? E1000E_MDIO_ERRORS_EXPECTED : errors;"
    "        tryErrors = errors;"
    "software reset asked for on a PCH card"
    "family-pch.c"
    "        .PhyResetMode = PhyResetModeNone, "
    "        .PhyResetMode = PhyResetModeSoftware, "
    "no software reset asked for on the 82574L"
    "family-82574.c"
    "    .PhyResetMode = PhyResetModeSoftware,"
    "    .PhyResetMode = PhyResetModeNone,"
    "reset mode not given to the common PHY code"
    "link.c"
    "        .ResetMode = family->PhyResetMode
"
    ""
    "software reset sent although none is asked for"
    "../common/phy.c"
    "    if (configuration->ResetMode == PhyResetModeSoftware) {"
    "    if (1) {"
    "control register writes held back"
    "family-pch-phy.c"
    "    // As in __Read, the standard registers are on page 0 with a fixed address.
"
    "    if (reg == PHY_BMCR) {
        return OS_EOK;
    }
"
    "PHY reset not allowed is not noticed"
    "family-pch-phy.c"
    "    while (!(__ReadState(controller) & E1000E_FWSM_PHY_RESET_OK)) {"
    "    while (0) {"
    "ME gets too little time"
    "family-pch-phy.c"
    "#define E1000E_PCH_RESET_ALLOWED_TIMEOUT_US 300000U"
    "#define E1000E_PCH_RESET_ALLOWED_TIMEOUT_US 200000U"
    "PHY reset too short"
    "family-pch-phy.c"
    "        status = E1000eWaitUs(E1000E_PCH_PHY_RESET_US);"
    "        status = OS_EOK;"
    "PHY kept in its reset"
    "family-pch-phy.c"
    "        status = E1000eMacWrite(controller, E1000E_CTRL, control);
    } else {"
    "        status = OS_EOK;
    } else {"
    "PHY kept in its reset after a failed wait"
    "family-pch-phy.c"
    "        (void)E1000eMacWrite(controller, E1000E_CTRL, control);
"
    ""
    "PHY settings not waited for"
    "family-pch-phy.c"
    "        if (value & E1000E_STATUS_LAN_INIT_DONE) {
            break;
        }
"
    "        if (1) {
            break;
        }
"
    "late PHY settings fail the reset"
    "family-pch-phy.c"
    "                controller->Device->Base.Id, waited, value);
            break;"
    "                controller->Device->Base.Id, waited, value);
            return OS_ETIMEOUT;"
    "bits of the PHY reset not cleared"
    "family-pch-phy.c"
    "    status = E1000eMacModify(controller, E1000E_STATUS, E1000E_STATUS_LAN_INIT_DONE, 0);"
    "    status = E1000eMacModify(controller, E1000E_STATUS, 0, E1000E_STATUS_LAN_INIT_DONE);"
    "no quiet time before the PHY settings"
    "family-pch-phy.c"
    "    status = E1000eWaitUs(E1000E_PCH_SETTINGS_QUIET_US);"
    "    status = OS_EOK;"
    "PHY settings written although the ME has the PHY"
    "family-pch-phy.c"
    "    // The ME can take the PHY again after the reset. The PHY is left alone then.
    status = E1000ePchPhyCheckReset(controller);"
    "    // The ME can take the PHY again after the reset. The PHY is left alone then.
    status = OS_EOK;"
    "host wake not turned off"
    "family-pch-phy.c"
    "    status = E1000ePchPhyModify(controller, E1000E_PCH_PHY_PORT, E1000E_PCH_PHY_PORT_HOST_WAKE, 0);"
    "    status = OS_EOK;"
    "settings written without being asked for"
    "family-pch-phy.c"
    "    if (!(config & E1000E_FEXTNVM_SW_CONFIG)) {
        return OS_EOK;
    }
"
    "    (void)config;
"
    "board settings written without a list"
    "family-pch-phy.c"
    "    if (size & E1000E_EXTCNF_SIZE_LENGTH_MASK) {"
    "    if (1 || size) {"
    "SMBus speed not lowered by one"
    "family-pch-phy.c"
    "        speed--;
"
    ""
    "SMBus speed cleared without a new one"
    "family-pch-phy.c"
    "    if (speed != 0) {
        speed--;"
    "    if (1) {
        speed--;"
    "LEDs not written"
    "family-pch-phy.c"
    "    return E1000ePchPhyWrite(controller, E1000E_PCH_PHY_LEDS, (uint16_t)leds);"
    "    (void)leds;
    return OS_EOK;"
    "power settings not written"
    "family-pch-phy.c"
    "    return __WritePowerSettings(controller);"
    "    return OS_EOK;"
    "copper setup missing"
    "family-pch-phy.c"
    "    status = E1000ePchPhyUnlockAfter(controller, __SetupCopper(controller));"
    "    status = E1000ePchPhyUnlockAfter(controller, OS_EOK);
    (void)__SetupCopper;"
    "link started although the ME has the PHY"
    "family-pch-phy.c"
    "    // (e1000_setup_link_ich8lan). This driver does not use the card then.
    status = __RequireReset(controller);"
    "    // (e1000_setup_link_ich8lan). This driver does not use the card then.
    status = OS_EOK;"
    "register read too early after the reset"
    "family-pch.c"
    "#define E1000E_PCH_RESET_WAIT_US 20000U"
    "#define E1000E_PCH_RESET_WAIT_US 10000U"
    "PHY not reset with the chip"
    "family-pch.c"
    "            reset |= E1000E_CTRL_PHY_RST;"
    "            reset |= 0;"
    "PHY reset although the ME forbids it"
    "family-pch.c"
    "            WARNING(\"e1000e %u: the management engine forbids a reset of the PHY, resetting the MAC alone\",
                controller->Device->Base.Id);"
    "            reset |= E1000E_CTRL_PHY_RST;"
    "stop fails when the ME forbids the PHY reset"
    "family-pch.c"
    "        } else if (status == OS_EBUSY) {"
    "        } else if (0) {"
    "PHY reset that was never prepared"
    "family-pch.c"
    "    if (controller->PhyState == E1000E_PHY_PREPARED) {"
    "    if (1) {"
    "PCH reset without the flag"
    "family-pch.c"
    "        lockStatus = E1000ePchPhyLock(controller);"
    "        lockStatus = OS_ETIMEOUT;"
    "PCH reset stopped by a missing flag"
    "family-pch.c"
    "resetting without the PHY access flag (%u)\", controller->Device->Base.Id, lockStatus);"
    "resetting without the PHY access flag (%u)\", controller->Device->Base.Id, lockStatus);
            return lockStatus;"
    "flag kept after a reset that failed"
    "family-pch.c"
    "        return lockStatus == OS_EOK ? E1000ePchPhyUnlockAfter(controller, status) : status;"
    "        return status;"
    "link not forgotten at the reset"
    "family-pch.c"
    "    E1000eLinkForget(controller);
"
    ""
    "PHY not finished after the reset"
    "family-pch.c"
    "        status = E1000ePchPhyFinishReset(controller);"
    "        status = OS_EOK;"
    "missing PHY setting fails the stop"
    "family-pch.c"
    "            WARNING(\"e1000e %u: writing the PHY settings after the reset failed: %u\",
                controller->Device->Base.Id, status);"
    "            return status;"
    "lost PCH card reset"
    "family-pch.c"
    "    if (__IsGone(controller)) {
        return OS_EOK;
    }

    // A PHY that was never"
    "    // A PHY that was never"
    "rings of a lost card looked at"
    "family-pch.c"
    "    if (__IsGone(controller)) {
        return OS_EOK;
    }

    status = E1000eMacWrite(controller, E1000E_PBA"
    "    status = E1000eMacWrite(controller, E1000E_PBA"
    "data fix on every I219"
    "family-pch.c"
    "    if (generation == E1000E_GENERATION_SPT) {"
    "    if (generation >= E1000E_GENERATION_SPT) {"
    "three DMA requests kept"
    "family-pch.c"
    "3U << 28,  2U << 28 }"
    "0,  0 }"
    "DMA clock fix one generation late"
    "family-pch.c"
    "    if (generation >= E1000E_GENERATION_TGP) {"
    "    if (generation > E1000E_GENERATION_TGP) {"
    "DMA clock fix one generation early"
    "family-pch.c"
    "    if (generation >= E1000E_GENERATION_TGP) {"
    "    if (generation >= E1000E_GENERATION_CNP) {"
    "arbitration of queue 1 not set up"
    "family-pch.c"
    "    status = __SetupArbitration(controller);"
    "    status = OS_EOK;
    (void)__SetupArbitration;"
    "arbitration ignores the DMA requests"
    "family-pch.c"
    "    if (!(transmit & E1000E_TCTL_MULR)) {"
    "    if (1 || transmit) {"
    "other receive descriptors kept"
    "family-pch.c"
    "    { E1000E_RFCTL,    E1000E_RFCTL_EXTEN,"
    "    { E1000E_RFCTL,    0,"
    "clocks not kept on for INTx"
    "family-pch.c"
    "generation >= E1000E_GENERATION_SPT && __UsesInterruptLine(controller)"
    "0 && __UsesInterruptLine(controller)"
    "clocks kept on for MSI"
    "family-pch.c"
    "generation >= E1000E_GENERATION_SPT && __UsesInterruptLine(controller)"
    "generation >= E1000E_GENERATION_SPT && (1 || __UsesInterruptLine(controller))"
    "clocks kept on for the I218"
    "family-pch.c"
    "generation >= E1000E_GENERATION_SPT && __UsesInterruptLine(controller)"
    "__UsesInterruptLine(controller)"
    "rings not emptied"
    "family-pch.c"
    "    return __FlushRings(controller);"
    "    (void)__FlushRings;
    return OS_EOK;"
    "rings of an I218 emptied"
    "family-pch.c"
    "controller->Family->Generation < E1000E_GENERATION_SPT) {
        return status;"
    "controller->Family->Generation < E1000E_GENERATION_LPT_LP) {
        return status;"
    "ring status not looked at"
    "family-pch.c"
    "    return status == OS_EOK && (value & E1000E_PCH_CONFIG_RING_STATUS_LEFTOVER);"
    "    return status == OS_EOK && (value || 1);"
    "wrong ring status word"
    "family-pch.c"
    "#define E1000E_PCH_CONFIG_RING_STATUS          0xE4U"
    "#define E1000E_PCH_CONFIG_RING_STATUS          0xE0U"
    "wrong ring status bit"
    "family-pch.c"
    "#define E1000E_PCH_CONFIG_RING_STATUS_LEFTOVER (1U << 8)"
    "#define E1000E_PCH_CONFIG_RING_STATUS_LEFTOVER (1U << 0)"
    "status read without a ring"
    "family-pch.c"
    "    if (E1000eRegisterRead(&controller->Registers, E1000E_TDLEN) == 0 || !__HasLeftovers(controller)) {"
    "    if (!__HasLeftovers(controller)) {"
    "rings of the firmware emptied"
    "family-pch.c"
    "    if (controller->Queues.Storage.Buffer == NULL) {"
    "    if (0) {"
    "transmitter not on for the flush"
    "family-pch.c"
    "    status = E1000eMacModify(controller, E1000E_TCTL, 0, E1000E_TCTL_EN);"
    "    status = OS_EOK;"
    "flush descriptor asks for a report"
    "family-pch.c"
    "E1000E_PCH_FLUSH_LENGTH | E1000E_TX_IFCS;"
    "E1000E_PCH_FLUSH_LENGTH | E1000E_TX_IFCS | E1000E_TX_RS;"
    "flush descriptor behind the last batch"
    "family-pch.c"
    "    tail = E1000eRegisterRead(&controller->Registers, E1000E_TDT);"
    "    tail = controller->Queues.Transmit.Producer % E1000E_TX_COUNT;"
    "flush tail does not wrap"
    "family-pch.c"
    "(tail + 1) % E1000E_TX_COUNT"
    "tail + 1"
    "rubbish in the tail register used"
    "family-pch.c"
    "    if (tail >= E1000E_TX_COUNT) {"
    "    if (0) {"
    "no time for the flush descriptor"
    "family-pch.c"
    "    return E1000eWaitUs(E1000E_PCH_FLUSH_TX_WAIT_US);"
    "    return OS_EOK;"
    "RX ring never emptied"
    "family-pch.c"
    "    if (status == OS_EOK && __HasLeftovers(controller)) {"
    "    if (0) {"
    "RX ring always emptied"
    "family-pch.c"
    "    if (status == OS_EOK && __HasLeftovers(controller)) {"
    "    if (status == OS_EOK) {"
    "receiver not on for the flush"
    "family-pch.c"
    "    status = E1000eMacModify(controller, E1000E_RCTL, 0, E1000E_RCTL_EN);"
    "    status = OS_EOK;"
    "engines left on after the flush"
    "family-pch.c"
    "    return __StopEngines(controller);"
    "    (void)__StopEngines;
    return OS_EOK;"
    "reset right after the flush"
    "family-pch.c"
    "    return E1000eWaitUs(E1000E_ENGINE_STOP_WAIT_US);"
    "    return OS_EOK;"
    "failed flush stops the reset"
    "family-pch.c"
    "        WARNING(\"e1000e %u: emptying the rings before the reset failed (%u), resetting anyway\",
            controller->Device->Base.Id, status);"
    "        return status;"
    "no steps for a new link"
    "family-pch.c"
    "        status = __LinkUp(controller, link);"
    "        status = OS_EOK;
        (void)__LinkUp;"
    "steps for a link that is down"
    "family-pch.c"
    "    if (link->Carrier) {
        status"
    "    if (1) {
        status"
    "wrong gap at 10 Mbit/s half duplex"
    "family-pch.c"
    "#define E1000E_PCH_GAP_10_HALF 0xFFU"
    "#define E1000E_PCH_GAP_10_HALF 0x7FU"
    "wide gap at full duplex too"
    "family-pch.c"
    "    if (link->Speed == 10 && !link->FullDuplex) {
        gap"
    "    if (link->Speed == 10) {
        gap"
    "I219 gap on the I218"
    "family-pch.c"
    "Generation >= E1000E_GENERATION_SPT && link->FullDuplex"
    "Generation >= E1000E_GENERATION_LPT && link->FullDuplex"
    "I219 gap at 1000 Mbit/s"
    "family-pch.c"
    "link->FullDuplex && link->Speed != 1000) {"
    "link->FullDuplex) {"
    "I219 gap at half duplex"
    "family-pch.c"
    "E1000E_GENERATION_SPT && link->FullDuplex && link->Speed"
    "E1000E_GENERATION_SPT && link->Speed"
    "receive settings swapped"
    "family-pch.c"
    "        slowest ? E1000E_PCH_RECEIVE_FAST : E1000E_PCH_RECEIVE_DEFAULT);"
    "        slowest ? E1000E_PCH_RECEIVE_DEFAULT : E1000E_PCH_RECEIVE_FAST);"
    "clock gate times swapped"
    "family-pch.c"
    "link->Speed == 1000 ? E1000E_PCH_CLOCK_GATE_FAST : E1000E_PCH_CLOCK_GATE_SLOW"
    "link->Speed == 1000 ? E1000E_PCH_CLOCK_GATE_SLOW : E1000E_PCH_CLOCK_GATE_FAST"
    "clock request at every speed"
    "family-pch.c"
    "    if (link->Speed == 1000) {
        status = E1000ePchPhyModify"
    "    if (1) {
        status = E1000ePchPhyModify"
    "transmit gap on the I218"
    "family-pch.c"
    "    if (controller->Family->Generation >= E1000E_GENERATION_SPT) {
        return __Setup"
    "    if (1) {
        return __Setup"
    "transmit gap missing"
    "family-pch.c"
    "        return __SetupTransmitGap(controller, link);"
    "        (void)__SetupTransmitGap;
        return OS_EOK;"
    "large transmit gap made smaller"
    "family-pch.c"
    "E1000E_PCH_PHY_TX_GAP_SHIFT >= E1000E_PCH_TX_GAP_MIN) {"
    "E1000E_PCH_PHY_TX_GAP_SHIFT == E1000E_PCH_TX_GAP_MIN) {"
    "wrong transmit gap at low speed"
    "family-pch.c"
    "#define E1000E_PCH_TX_GAP_SLOW 0xC023U"
    "#define E1000E_PCH_TX_GAP_SLOW 0xC021U"
    "PHY not given back after the link steps"
    "family-pch.c"
    "    return E1000ePchPhyUnlockAfter(controller, __SetupPhyForLink(controller, link));"
    "    return __SetupPhyForLink(controller, link);"
    "blocked DMA not named"
    "family-pch.c"
    "    if ((state & E1000E_STATUS_PCIM_STATE) &&"
    "    if (0 && (state & E1000E_STATUS_PCIM_STATE) &&"
    "beacon time not set"
    "family-pch.c"
    "    status = E1000eMacModify(controller, E1000E_FEXTNVM4, E1000E_FEXTNVM4_BEACON_MASK, E1000E_FEXTNVM4_BEACON_8_US);"
    "    status = OS_EOK;"
    "K1 fix missing"
    "family-pch.c"
    "        return __FixK1(controller, link);"
    "        (void)__FixK1;
        return OS_EOK;"
    "K1 fix on the I217"
    "family-pch.c"
    "    if (controller->Family->Generation == E1000E_GENERATION_LPT_LP) {"
    "    if (controller->Family->Generation <= E1000E_GENERATION_LPT_LP) {"
    "K1 not turned off for the change"
    "family-pch.c"
    "    status = __WriteK1(controller, value & ~E1000E_PCH_K1_CONFIG_ENABLE);"
    "    status = OS_EOK;"
    "K1 not given time"
    "family-pch.c"
    "    status = E1000eWaitUs(E1000E_PCH_K1_WAIT_US);"
    "    status = OS_EOK;"
    "K1 left off"
    "family-pch.c"
    "    return __WriteK1(controller, value);"
    "    return OS_EOK;"
    "clock setting not turned on"
    "family-pch.c"
    "    status = E1000eMacModify(controller, E1000E_FEXTNVM6, 0, E1000E_FEXTNVM6_REQ_PLL_CLK);"
    "    status = OS_EOK;"
    "K1 register read too early"
    "family-pch.c"
    "    return E1000eWaitUs(E1000E_PCH_KMRN_WAIT_US);"
    "    return OS_EOK;"
    "timeout changed on newer PHYs"
    "family-pch.c"
    "#define E1000E_PCH_K1_LAST_REVISION 5U"
    "#define E1000E_PCH_K1_LAST_REVISION 6U"
    "timeout not changed on PHY revision 5"
    "family-pch.c"
    "#define E1000E_PCH_K1_LAST_REVISION 5U"
    "#define E1000E_PCH_K1_LAST_REVISION 4U"
    "timeout changed at 100 Mbit/s full duplex"
    "family-pch.c"
    "        !(link->Speed == 100 && link->FullDuplex)) {"
    "        1) {"
    "timeouts swapped"
    "family-pch.c"
    "    if (link->Carrier && revision <= E1000E_PCH_K1_LAST_REVISION &&
        !(link->Speed == 100 && link->FullDuplex)) {
        if (link->Speed == 100) {"
    "    if (link->Carrier && revision <= E1000E_PCH_K1_LAST_REVISION &&
        !(link->Speed == 100 && link->FullDuplex)) {
        if (link->Speed != 100) {"
    "K1 off setting not copied"
    "family-pch.c"
    "analog & E1000E_FEXTNVM6_K1_OFF);"
    "analog & 0U);"
    "K1 off setting copied on newer chips"
    "family-pch.c"
    "    if (controller->Family->Generation == E1000E_GENERATION_SPT) {
        analog"
    "    if (controller->Family->Generation >= E1000E_GENERATION_SPT) {
        analog"
    "memory error not noticed"
    "family-pch.c"
    "    if (!(causes & E1000E_ICR_ECCER)) {"
    "    if (1 || causes) {"
)

# Copies the drivers and the tests to $mutant, and changes one text in the copy:
# the file as a path from modules/eth/e1000e, the text and its replacement. The
# tests include the driver headers by relative path, so they are copied next to
# the changed driver.
mutant="$temporary/mutant"
make_mutant() {
    rm -rf "$mutant"
    mkdir -p "$mutant/modules/eth" "$mutant/testing/ethernet"
    cp -r "$root/modules/eth/e1000e" "$mutant/modules/eth/"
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

# Runs every $2-th mutation of the list, starting with number $1 (from zero).
run_mutations() {
    local i name

    for ((i = $1 * 4; i < ${#mutations[@]}; i += $2 * 4)); do
        name=${mutations[i]}
        make_mutant "${mutations[i + 1]}" "${mutations[i + 2]}" "${mutations[i + 3]}"
        if build_and_run "$mutant"; then
            echo "Mutation survived: $name" >&2
            exit 1
        fi
        expect_failed_check "$name"
    done
}

# Stops the workers that still run, and waits for them before their directories
# are removed. A worker ends once its current command is done.
stop_workers() {
    local running

    running=$(jobs -pr)
    if [[ -n $running ]]; then
        # shellcheck disable=SC2086 # One process ID per word.
        kill $running 2>/dev/null || true
    fi
    wait
    rm -rf "$temporary"
}

if [[ $jobs == 1 ]]; then
    run_mutations 0 1
else
    # Each worker is a subshell with its own directory. It stops at its first
    # failure, and the other workers finish their part of the list. The errors are
    # printed at the end, so that they do not mix with the lines of other workers.
    trap stop_workers EXIT
    workers=()
    for ((job = 0; job < jobs; job++)); do
        mkdir "$temporary/worker$job"
        (
            trap 'exit 1' TERM
            temporary="$temporary/worker$job"
            mutant="$temporary/mutant"
            run_mutations "$job" "$jobs"
        ) 2> "$temporary/worker$job/errors" &
        workers+=("$!")
    done
    failed=0
    for worker in "${workers[@]}"; do
        wait "$worker" || failed=1
    done
    cat "$temporary"/worker*/errors >&2
    if [[ $failed != 0 ]]; then
        exit 1
    fi
fi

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
