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
 * The programs that ringclient starts next to the one that runs the cases. Each
 * returns 0, or the bits of enum RingTestExit for what failed.
 */

#ifndef __RINGFULL_CHILDREN_H__
#define __RINGFULL_CHILDREN_H__

#include <os/osdefs.h>

// Exit codes. They are bits, as both cases of a group can fail.
enum RingTestExit {
    RING_TEST_EXIT_FIRST_FAILED = 1,
    RING_TEST_EXIT_SECOND_FAILED = 2
};

/**
 * @brief The client of the cases 1 and 2. It makes RING_TEST_REQUESTS requests,
 * reads nothing for 2 seconds, and then reads all answers.
 *
 * @return The exit code. The first case is 1, the second is 2.
 */
extern int
RingTestFloodMain(void);

/**
 * @brief The subscriber of the cases 3 and 4. It never reads an event. It ends when
 * the step is RING_TEST_STEP_END, or some time after the service stopped answering.
 *
 * @return The exit code. Both bits are set when it could not subscribe.
 */
extern int
RingTestSubscriberMain(void);

/**
 * @brief The client of case 5. It has requests in handlers of the service, in the
 * full ring of the service and past that, and then the service ends.
 *
 * @return The exit code. The first case is 5.
 */
extern int
RingTestEndMain(void);

#endif //!__RINGFULL_CHILDREN_H__
