// The common USB manager hands the slot transfers of a pipe to
// modules/serial/usb/common/transfer/pipe.c. A test that builds the manager
// without pipes includes this file: its controllers never have a pipe, so
// none of these is ever reached with one.
void
UsbPipeTransferEnded(
    _In_ UsbManagerTransfer_t* transfer)
{
    (void)transfer;
    abort();
}

void
UsbPipeTransferRetired(
    _In_ UsbManagerTransfer_t* transfer)
{
    (void)transfer;
    abort();
}

oserr_t
UsbPipeDetachForTransfer(
    _In_ UsbManagerController_t* controller,
    _In_ UsbManagerTransfer_t*   transfer)
{
    (void)controller; (void)transfer;
    abort();
}

void
UsbPipesSendResults(
    _In_ UsbManagerController_t* controller)
{
    (void)controller;
}

void
UsbPipesDeviceDetached(
    _In_ UsbManagerController_t* controller,
    _In_ const USBAddress_t*     address)
{
    (void)controller; (void)address;
}

bool
UsbPipesAnswerRequests(
    _In_ UsbManagerController_t* controller)
{
    (void)controller;
    return false;
}

oserr_t
UsbPipesDetach(
    _In_ UsbManagerController_t* controller,
    _In_ const USBAddress_t*     address)
{
    (void)controller; (void)address;
    return OS_EOK;
}

void
UsbPipesDestroyAll(
    _In_ UsbManagerController_t* controller)
{
    (void)controller;
}
