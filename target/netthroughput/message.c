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
 * Reading and writing the messages of the network throughput test. message.h
 * describes the layout.
 */

#include "message.h"

// "VNTP", the first four bytes of every datagram of this test.
#define __MAGIC 0x564E5450U

#define __OFFSET_MAGIC      0U
#define __OFFSET_TYPE       4U
#define __OFFSET_DIRECTIONS 5U
#define __OFFSET_SIZE       6U
#define __OFFSET_RUN        8U
#define __OFFSET_SEQUENCE   12U

static void
__Write32(
    _Out_ uint8_t* buffer,
    _In_  uint32_t value)
{
    buffer[0] = (uint8_t)(value >> 24);
    buffer[1] = (uint8_t)(value >> 16);
    buffer[2] = (uint8_t)(value >> 8);
    buffer[3] = (uint8_t)value;
}

static uint32_t
__Read32(
    _In_ const uint8_t* buffer)
{
    return ((uint32_t)buffer[0] << 24) | ((uint32_t)buffer[1] << 16) |
           ((uint32_t)buffer[2] << 8) | (uint32_t)buffer[3];
}

void
MessageWriteHeader(
    _Out_ uint8_t*               buffer,
    _In_  const MessageHeader_t* header)
{
    __Write32(&buffer[__OFFSET_MAGIC], __MAGIC);
    buffer[__OFFSET_TYPE] = (uint8_t)header->Type;
    buffer[__OFFSET_DIRECTIONS] = (uint8_t)header->Directions;
    buffer[__OFFSET_SIZE] = (uint8_t)(header->Size >> 8);
    buffer[__OFFSET_SIZE + 1] = (uint8_t)header->Size;
    __Write32(&buffer[__OFFSET_RUN], header->Run);
    __Write32(&buffer[__OFFSET_SEQUENCE], header->Sequence);
}

void
MessageWriteSequence(
    _Out_ uint8_t* buffer,
    _In_  uint32_t sequence)
{
    __Write32(&buffer[__OFFSET_SEQUENCE], sequence);
}

bool
MessageReadHeader(
    _In_  const uint8_t*   buffer,
    _In_  size_t           length,
    _Out_ MessageHeader_t* headerOut)
{
    if (length < MESSAGE_HEADER_SIZE || __Read32(&buffer[__OFFSET_MAGIC]) != __MAGIC) {
        return false;
    }

    headerOut->Type = (enum MessageType)buffer[__OFFSET_TYPE];
    headerOut->Directions = buffer[__OFFSET_DIRECTIONS];
    headerOut->Size = ((uint32_t)buffer[__OFFSET_SIZE] << 8) | buffer[__OFFSET_SIZE + 1];
    headerOut->Run = __Read32(&buffer[__OFFSET_RUN]);
    headerOut->Sequence = __Read32(&buffer[__OFFSET_SEQUENCE]);
    return true;
}

void
MessageWriteValue(
    _Out_ uint8_t*     buffer,
    _In_  unsigned int index,
    _In_  uint32_t     value)
{
    __Write32(&buffer[MESSAGE_HEADER_SIZE + (index * 4U)], value);
}

uint32_t
MessageReadValue(
    _In_ const uint8_t* buffer,
    _In_ unsigned int   index)
{
    return __Read32(&buffer[MESSAGE_HEADER_SIZE + (index * 4U)]);
}
