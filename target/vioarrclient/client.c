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
 * Window client test (see README.md): the job of both programs, and their last line.
 */

#include <os/syslog.h>
#include <stdlib.h>

#include "client.h"

void
ClientJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    enum ClientRole role = (enum ClientRole)(uintptr_t)argument;
    struct Client   client = {
        .Name = role == CLIENT_FIRST ? "vioarrclient" : "vioarrclient2",
        .Session = { .ID = UUID_INVALID },
        .NextId = role == CLIENT_FIRST ? CLIENT_FIRST_IDS : CLIENT_SECOND_IDS,
        .Scene = "open"
    };
    int status;
    _CRT_UNUSED(cancellationToken);

    status = ClientConnect(&client);
    if (status == 0) {
        status = role == CLIENT_FIRST ? ClientRunScenes(&client) : ClientRunSteady(&client);
    }
    ClientDisconnect(&client);

    // closing the session can fail as well, which leaves a reason
    if (status != 0 || client.Reason[0] != '\0') {
        ERROR("%s: FAIL %s: %s", client.Name, client.Scene, client.Reason);
        exit(EXIT_FAILURE);
    }
    DEBUG("%s: PASS window steady after", client.Name);
    exit(EXIT_SUCCESS);
}
