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
 * The grant tokens of the kernel for the tests of the Vioarr server on a Linux host. A token is
 * refused for the same reasons as in kernel/handles/grants.c, and a mapping of its memory as in
 * kernel/memory/shm/view.c. The memory itself belongs to the test.
 */

#ifndef __TOKEN_HOST_H__
#define __TOKEN_HOST_H__

#include <os/grants.h>
#include <os/shm.h>
#include <stdbool.h>
#include <string.h>

#define HOST_PAGE_SIZE  4096U
#define HOST_TOKENS     1024
#define HOST_TOKEN_BASE 900U

enum HostTokenState {
    HOST_TOKEN_FREE,
    HOST_TOKEN_ACTIVE,
    HOST_TOKEN_USED,
    HOST_TOKEN_REVOKED
};

struct HostToken {
    enum HostTokenState State;
    uuid_t              Resource;
    GrantToken_t        Token;
};

static struct HostToken g_hostTokens[HOST_TOKENS];

/** Returns whether a part is inside of a length. The sum is not calculated, as it could overflow. */
static bool
HostRangeContains(size_t length, size_t offset, size_t size)
{
    return size != 0 && offset <= length && size <= length - offset;
}

/** Puts a token with these options into the table. The caller has checked them. */
static oserr_t
HostTokenAdd(uuid_t resource, const GrantTokenOptions_t* options, GrantToken_t* tokenOut)
{
    for (unsigned int i = 0; i < HOST_TOKENS; i++) {
        struct HostToken* entry = &g_hostTokens[i];
        if (entry->State != HOST_TOKEN_FREE) {
            continue;
        }

        memset(&entry->Token, 0, sizeof(entry->Token));
        entry->State = HOST_TOKEN_ACTIVE;
        entry->Resource = resource;
        entry->Token.Version = GRANT_TOKEN_VERSION;
        entry->Token.ExportGlobalHandleID = HOST_TOKEN_BASE + i;
        entry->Token.ControlHandleID = HOST_TOKEN_BASE + i;
        entry->Token.Options = *options;
        memset(entry->Token.Secret, (int)(0x30 + i), sizeof(entry->Token.Secret));
        *tokenOut = entry->Token;
        return OS_EOK;
    }
    return OS_EOOM;
}

/** Makes a token for memory of this size. */
static oserr_t
HostTokenCreate(uuid_t memory, size_t memorySize, const GrantTokenOptions_t* options, GrantToken_t* tokenOut)
{
    unsigned int scopes = GrantTokenScopeRead | GrantTokenScopeWrite;

    if (options->ResourceType != GrantTokenResourceTypeSHM || options->TargetType != GrantTokenTargetTypeAny ||
        options->TargetGlobalHandleID != UUID_INVALID || options->Scope == 0 || (options->Scope & ~scopes) != 0 ||
        (options->Flags & ~(unsigned int)GrantTokenFlagsSingleUse) != 0 ||
        !HostRangeContains(memorySize, options->Data.SHM.Offset, options->Data.SHM.Length)) {
        return OS_EINVALPARAMS;
    }
    return HostTokenAdd(memory, options, tokenOut);
}

static struct HostToken*
HostTokenFind(uuid_t id)
{
    if (id < HOST_TOKEN_BASE || id >= HOST_TOKEN_BASE + HOST_TOKENS) {
        return NULL;
    }
    return &g_hostTokens[id - HOST_TOKEN_BASE];
}

/**
 * Uses a token for a resource of this type. group is the security group of the caller. Every field must
 * be the one that the kernel gave out.
 */
static oserr_t
HostTokenImportAs(const GrantToken_t* token, GrantTokenResourceType_t type, uuid_t group, uuid_t* resourceOut)
{
    struct HostToken*   entry = HostTokenFind(token->ExportGlobalHandleID);
    const GrantToken_t* real;

    // the record of a token goes when it is revoked, also after its use
    if (entry == NULL || entry->State == HOST_TOKEN_FREE || entry->State == HOST_TOKEN_REVOKED) {
        return OS_EINVALPARAMS;
    }

    real = &entry->Token;
    if (token->Version != real->Version || token->Options.ResourceType != real->Options.ResourceType ||
        token->Options.TargetType != real->Options.TargetType ||
        token->Options.TargetGlobalHandleID != real->Options.TargetGlobalHandleID ||
        token->Options.Scope != real->Options.Scope || token->Options.Flags != real->Options.Flags ||
        token->Options.Data.Words[0] != real->Options.Data.Words[0] ||
        token->Options.Data.Words[1] != real->Options.Data.Words[1] ||
        memcmp(token->Secret, real->Secret, sizeof(real->Secret)) != 0) {
        return OS_EINVALPARAMS;
    }

    if (real->Options.ResourceType != type) {
        return OS_EINVALPARAMS;
    }
    if (real->Options.TargetType == GrantTokenTargetTypeSpecific && real->Options.TargetGlobalHandleID != group) {
        return OS_EPERMISSIONS;
    }
    if (entry->State != HOST_TOKEN_ACTIVE) {
        return OS_ECANCELLED;
    }
    if (real->Options.Flags & GrantTokenFlagsSingleUse) {
        entry->State = HOST_TOKEN_USED;
    }
    *resourceOut = entry->Resource;
    return OS_EOK;
}

/** Uses a token for memory. These are for any process. */
static oserr_t
HostTokenImport(const GrantToken_t* token, uuid_t* memoryOut)
{
    return HostTokenImportAs(token, GrantTokenResourceTypeSHM, UUID_INVALID, memoryOut);
}

static oserr_t
HostTokenRevoke(uuid_t control)
{
    struct HostToken* entry = HostTokenFind(control);

    if (entry == NULL || (entry->State != HOST_TOKEN_ACTIVE && entry->State != HOST_TOKEN_USED)) {
        return OS_ENOENT;
    }
    entry->State = HOST_TOKEN_REVOKED;
    return OS_EOK;
}

/** Checks a mapping of memory that was attached with a token. */
static oserr_t
HostTokenCheckMap(const GrantTokenOptions_t* options, size_t offset, size_t length, unsigned int access)
{
    size_t first = options->Data.SHM.Offset + offset;

    if (!HostRangeContains(options->Data.SHM.Length, offset, length) ||
        (access & ~(SHM_ACCESS_READ | SHM_ACCESS_WRITE | SHM_ACCESS_EXECUTE | SHM_ACCESS_COMMIT)) != 0) {
        return OS_EINVALPARAMS;
    }
    if (!(access & SHM_ACCESS_READ) || (access & SHM_ACCESS_EXECUTE) ||
        ((access & SHM_ACCESS_WRITE) && !(options->Scope & GrantTokenScopeWrite))) {
        return OS_EPERMISSIONS;
    }

    // a page is mapped completely, so no page may have bytes that the token does not name
    if (first % HOST_PAGE_SIZE != 0 || length % HOST_PAGE_SIZE != 0) {
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

#endif //!__TOKEN_HOST_H__
