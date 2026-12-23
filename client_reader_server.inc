// The parts of client_reader_test.c for services and drivers: doubles of the
// Gracht server, and the start of the modelled program. No request reaches the
// server, so its link has no events.

static char* g_arguments[] = { "program", "--api-path", "/service/test", NULL };

char** __crt_argv(int* argcOut) { *argcOut = 3; return g_arguments; }

// The start-up code ends the program when its set up fails.
void __TestExit(int code) { printf("line %d: exit(%i)\n", __LINE__, code); fflush(NULL); _exit(1); }

int gracht_link_vali_create(struct gracht_link_vali** linkOut) { *linkOut = (struct gracht_link_vali*)0x2000; return 0; }
void gracht_link_vali_set_listen(struct gracht_link_vali* link, int listen) { (void)link; (void)listen; }
void gracht_link_vali_set_address(struct gracht_link_vali* link, IPCAddress_t* address) { (void)link; (void)address; }
gracht_conn_t gracht_link_get_handle(struct gracht_link* link) { (void)link; return SERVER_IOD; }
void gracht_server_configuration_init(gracht_server_configuration_t* config) { memset(config, 0, sizeof(*config)); }
void gracht_server_configuration_set_aio_descriptor(gracht_server_configuration_t* config, gracht_handle_t descriptor)
{ config->set_descriptor = descriptor; }
void gracht_server_configuration_set_num_workers(gracht_server_configuration_t* config, int workerCount)
{ (void)config; (void)workerCount; }
int gracht_server_create(gracht_server_configuration_t* config, gracht_server_t** serverOut)
{ (void)config; *serverOut = (gracht_server_t*)0x3000; return 0; }
int gracht_server_add_link(gracht_server_t* server, struct gracht_link* link) { (void)server; (void)link; return 0; }
int gracht_server_handle_event(gracht_server_t* server, gracht_conn_t handle, unsigned int events)
{ (void)server; (void)handle; (void)events; CHECK(!"a client event must not reach the server"); return 0; }
int usched_deadline_after_us(uint64_t microseconds, struct timespec* until)
{ (void)microseconds; (void)until; CHECK(!"the loop only pauses for requests"); return -1; }
uuid_t GetNativeHandle(int iod) { return (uuid_t)iod; }

#if defined(START_SERVICE)
void
ServiceInitialize(struct ServiceStartupOptions* options)
{
    CHECK(options->Server != NULL);
    g_program();
    __Finish(EXIT_CODE);
}
#else
uuid_t OSServiceGetDevice(void) { return 3; }
int sys_device_notify(gracht_client_t* client, struct gracht_message_context* context,
                      const uuid_t driverId, const uuid_t driverHandle)
{ (void)client; (void)context; (void)driverId; (void)driverHandle; return 0; }
void OnUnload(void) { }
oserr_t OnEvent(struct ioset_event* event) { (void)event; CHECK(!"a client event must not reach the driver"); return OS_ENOENT; }

oserr_t
OnLoad(void)
{
    g_program();
    __Finish(EXIT_CODE);
}
#endif
