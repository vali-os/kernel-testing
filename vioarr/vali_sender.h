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
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * The sender of a message as gracht describes it on Vali, for the tests of the Vioarr server on a Linux
 * host. Gracht has another description on Linux, without the principal, so core/vioarr_session_vali.c
 * does not compile with it. The runners put this header in front of every file, so that all of them have
 * the same message.
 */

#ifndef __VALI_SENDER_H__
#define __VALI_SENDER_H__

#define MOLLENOS
#include <gracht/types.h>
#undef MOLLENOS

#endif //!__VALI_SENDER_H__
