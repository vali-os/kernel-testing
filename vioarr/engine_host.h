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
 * What the draw job of the Vioarr server (core/engine/core/vioarr_engine_vali.c) needs to compile
 * on a Linux host. engine_test.py puts this header in front of the file.
 */

#ifndef __ENGINE_HOST_H__
#define __ENGINE_HOST_H__

// Vali's threads.h has these two next to the C11 names. The host has its own threads.h.
#define MUTEX_INIT(type) { type, 0, { 0, 0 }, NULL, NULL }
#define COND_INIT        { { 0, 0 }, NULL }

#endif //!__ENGINE_HOST_H__
