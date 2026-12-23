/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * The part that both programs of the network driver end test use: asking netd
 * how the interface of the network card is configured (protocols/netconfig.gr).
 */

#ifndef __INTERFACE_QUERY_H__
#define __INTERFACE_QUERY_H__

#include <os/osdefs.h>

/**
 * @brief What netd says about the first interface of the system. The test
 * images have one network card, so this is the interface of that card.
 */
enum TestInterfaceState {
    // netd answered that it has no interface.
    TEST_INTERFACE_NONE,
    // The interface exists. Its adapter does not run, or it has no lease.
    TEST_INTERFACE_NOT_READY,
    // The adapter runs with link, and the DHCP client has a lease.
    TEST_INTERFACE_BOUND
};

typedef struct TestInterface {
    enum TestInterfaceState State;
    // The ID of the interface in netd and of its device in deviced. Both are 0
    // without an interface.
    uint32_t                Id;
    uuid_t                  Device;
} TestInterface_t;

/**
 * @brief Asks netd for its first interface. Must run in a job of a service or
 * driver, as the answer is read by the event loop of the process.
 *
 * @param interfaceOut Receives the answer on success. Must be writable.
 * @return OS_EOK when netd answered, also when it has no interface. OS_ENOENT
 *         when netd is not started yet, OS_ETIMEOUT when no answer came in
 *         time, or another error. Every error but OS_ENOENT is logged.
 */
extern oserr_t
TestInterfaceQuery(
    _Out_ TestInterface_t* interfaceOut);

#endif //!__INTERFACE_QUERY_H__
