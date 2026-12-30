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

#include <os/syslog.h>
#include <errno.h>
#include <gracht/client.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/services/lookup.h>
#include <string.h>

#include <sys_netconfig_service_client.h>

#include "interface_query.h"

// How long to wait for one answer of netd, in milliseconds. netd gives up on a
// query after 5 seconds and answers with the error, so this must be longer.
#define __ANSWER_LIMIT_MS 6000

// Waits for the answer to a request. After an error the request is given up,
// and a late answer is dropped.
static oserr_t
__AwaitAnswer(
    _In_ struct gracht_message_context* context)
{
    oserr_t oserr = OS_EUNKNOWN;
    int     status;

    status = gracht_client_await_timeout(
        GetGrachtClient(),
        context,
        GRACHT_AWAIT_ASYNC,
        __ANSWER_LIMIT_MS
    );
    if (status == 0) {
        status = gracht_client_get_status(GetGrachtClient(), context);
        if (status == GRACHT_MESSAGE_COMPLETED) {
            return OS_EOK;
        }
        ERROR("netdriverend: the query to netd failed: status %i", status);
    } else if (errno == ETIMEDOUT) {
        ERROR("netdriverend: netd did not answer within %u ms", __ANSWER_LIMIT_MS);
        oserr = OS_ETIMEOUT;
    } else {
        ERROR("netdriverend: waiting for netd failed: errno %i", errno);
    }

    status = gracht_client_abandon(GetGrachtClient(), context);
    if (status != 0) {
        ERROR("netdriverend: giving up request %u failed: errno %i", context->message_id, errno);
    }
    return oserr;
}

oserr_t
TestInterfaceQuery(
    _Out_ TestInterface_t* interfaceOut)
{
    // The handle is looked up once. netd can register its path at any time during
    // the boot. With a second lookup the check below could see netd while the
    // message has no valid address.
    uuid_t                   netd = OSServiceGetNet();
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(netd);
    struct sys_netif_info    info;
    oserr_t                  oserr;
    oserr_t                  result;
    int                      status;

    memset(interfaceOut, 0, sizeof(TestInterface_t));
    interfaceOut->State = TEST_INTERFACE_NONE;
    if (netd == UUID_INVALID) {
        return OS_ENOENT;
    }

    // No interface has ID 0, so this asks for the first one. netd registers its
    // path when it can receive messages, so a failed send is always an error.
    status = sys_netconfig_get_interface(GetGrachtClient(), &msg.base, 0);
    if (status != 0) {
        ERROR("netdriverend: sending the query to netd failed: %i, errno %i", status, errno);
        return OS_ECONNABORTED;
    }

    oserr = __AwaitAnswer(&msg.base);
    if (oserr != OS_EOK) {
        return oserr;
    }

    memset(&info, 0, sizeof(info));
    status = sys_netconfig_get_interface_result(GetGrachtClient(), &msg.base, &result, &info);
    if (status != 0) {
        ERROR("netdriverend: reading the answer of netd failed: %i, errno %i", status, errno);
        return OS_EPROTOCOL;
    }

    if (result == OS_EOK) {
        interfaceOut->State = TEST_INTERFACE_NOT_READY;
        interfaceOut->Id = info.id;
        interfaceOut->Device = info.device;
        if (info.adapter == SYS_NETIF_ADAPTER_RUNNING && info.link == SYS_NETIF_LINK_UP &&
            info.dhcp == SYS_NETIF_DHCP_BOUND && info.address.family == SYS_NETIF_FAMILY_IPV4) {
            interfaceOut->State = TEST_INTERFACE_BOUND;
        }
    }
    sys_netif_info_destroy(&info);

    if (result != OS_EOK && result != OS_ENOENT) {
        ERROR("netdriverend: netd answered the query with %u", result);
        return result;
    }
    return OS_EOK;
}
