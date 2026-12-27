// Reserves a message of the controller with the given ID, for the interrupt tests
// that look at one slot. The kernel finds the controller once per group
// (__ReserveGroup) and has no call for one message.

/**
 * @brief Reserve a disabled message interrupt for exclusive use by controller ID.
 *
 * @param domain     Controller ID. Zero selects the platform controller for kernel
 *                   handlers.
 * @param ordinal    Zero-based message slot, below the controller's capacity.
 * @param flags      Handler options. The core adds the message and exclusive-use flags.
 * @param idOut      Receives the reservation ID, or UUID_INVALID on failure.
 * @param messageOut Receives the hardware message. It stays the same afterward.
 * @return OS_EOK, OS_EBUSY if the slot is in use, OS_EINVALPARAMS if an
 *         output is missing or the flags are not for a message, or another error.
 */
static oserr_t
__ReserveTestMessage(
    _In_  uuid_t              domain,
    _In_  uint32_t            ordinal,
    _In_  unsigned int        flags,
    _Out_ uuid_t*             idOut,
    _Out_ InterruptMessage_t* messageOut)
{
    SystemInterruptController_t* controller;
    oserr_t                      status;

    if (idOut == NULL || messageOut == NULL) {
        return OS_EINVALPARAMS;
    }

    *idOut = UUID_INVALID;
    if (flags & (INTERRUPT_SOFT | INTERRUPT_VECTOR)) {
        return OS_EINVALPARAMS;
    }

    status = InterruptMessageControllerLookup(domain, !!(flags & INTERRUPT_KERNEL), &controller);
    if (status != OS_EOK) {
        return status;
    }
    return InterruptReserveMessageController(controller, ordinal, flags, idOut, messageOut);
}
