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
 * The messages between the network throughput test (netthroughput.c) and its peer
 * (testing/net/throughput_peer.py). Both files must agree on this layout.
 *
 * Every datagram starts with a header of 16 bytes. All fields are big endian:
 *   0  uint32  __MAGIC in message.c
 *   4  uint8   type (enum MessageType)
 *   5  uint8   directions of the run (THROUGHPUT_RECEIVE and THROUGHPUT_SEND)
 *   6  uint16  payload bytes of each data datagram of the run
 *   8  uint32  number of the run
 *   12 uint32  sequence number
 * A data datagram is filled up to the size of the run. Its content after the
 * header has no meaning. Every other message has 8 uint32 values after the
 * header. The comment of its type says what they hold. Values that are not named
 * are 0.
 */

#ifndef __MESSAGE_H__
#define __MESSAGE_H__

#include <os/osdefs.h>
#include <stdbool.h>

// The directions of a run, seen from the guest. A run can have both. A run with
// none only measures the round trip of the probes.
#define THROUGHPUT_RECEIVE 0x1U
#define THROUGHPUT_SEND    0x2U

// The ports of the peer and of the guest. The control port has the same number
// on both sides. The peer names its data port in MESSAGE_RUN.
#define THROUGHPUT_CONTROL_PORT 47800U
#define THROUGHPUT_DATA_PORT    47801U

#define MESSAGE_HEADER_SIZE 16U
#define MESSAGE_VALUES      8U
#define MESSAGE_SIZE        (MESSAGE_HEADER_SIZE + (MESSAGE_VALUES * 4U))

enum MessageType {
    // Guest to 255.255.255.255, once a second, from any port. The peer finds the
    // address of the guest by it.
    MESSAGE_HELLO = 1,
    // Peer to guest. Starts a run. Values: milliseconds that the guest sends,
    // data port of the peer.
    MESSAGE_RUN = 2,
    // Guest to peer, from the data port. The guest counts from now on.
    MESSAGE_READY = 3,
    // A datagram of the load, in either direction.
    MESSAGE_DATA = 4,
    // Peer to guest. Ends a run. Values: datagrams the peer sent, microseconds
    // it took, datagrams the peer received. The peer sends it twice: first to the
    // data port, where it stands behind every datagram that arrived before it and
    // stops the counting, and then to the control port, which asks for the result.
    MESSAGE_END = 5,
    // Guest to peer, the answer to MESSAGE_END. Values: datagrams received, gaps,
    // late datagrams, bad datagrams, datagrams sent, microseconds it took,
    // sends that failed, SO_ERROR of the send socket.
    MESSAGE_RESULT = 6,
    // Peer to guest, during a run.
    MESSAGE_PROBE = 7,
    // Guest to peer. The probe, sent back at once.
    MESSAGE_ECHO = 8
};

/**
 * @brief The header of a datagram in the byte order of the machine.
 */
typedef struct MessageHeader {
    enum MessageType Type;
    unsigned int     Directions;
    uint32_t         Size;
    uint32_t         Run;
    uint32_t         Sequence;
} MessageHeader_t;

/**
 * @brief Writes a header.
 *
 * @param buffer Receives MESSAGE_HEADER_SIZE bytes.
 * @param header The header to write.
 */
extern void
MessageWriteHeader(
    _Out_ uint8_t*               buffer,
    _In_  const MessageHeader_t* header);

/**
 * @brief Writes only the sequence number of a header that is already written.
 *
 * @param buffer   The start of the datagram.
 * @param sequence The new sequence number.
 */
extern void
MessageWriteSequence(
    _Out_ uint8_t* buffer,
    _In_  uint32_t sequence);

/**
 * @brief Reads a header. Does not check that the type is known.
 *
 * @param buffer    The datagram.
 * @param length    Bytes in the datagram.
 * @param headerOut Receives the header.
 * @return false if the datagram is too short or is not one of this test.
 */
extern bool
MessageReadHeader(
    _In_  const uint8_t*   buffer,
    _In_  size_t           length,
    _Out_ MessageHeader_t* headerOut);

/**
 * @brief Writes one of the values after the header.
 *
 * @param buffer The start of the message, at least MESSAGE_SIZE bytes long.
 * @param index  Which value, below MESSAGE_VALUES.
 * @param value  The value to write.
 */
extern void
MessageWriteValue(
    _Out_ uint8_t*     buffer,
    _In_  unsigned int index,
    _In_  uint32_t     value);

/**
 * @brief Reads one of the values after the header.
 *
 * @param buffer The start of the message, at least MESSAGE_SIZE bytes long.
 * @param index  Which value, below MESSAGE_VALUES.
 * @return The value.
 */
extern uint32_t
MessageReadValue(
    _In_ const uint8_t* buffer,
    _In_ unsigned int   index);

#endif //!__MESSAGE_H__
