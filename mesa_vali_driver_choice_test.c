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
 * Host test of how Mesa on Vali chooses between the V3D driver and the
 * software renderer llvmpipe. It includes two files of librt/mesa, compiled
 * for the Linux host as if for Vali: the device open of the V3D layer
 * (src/broadcom/vali/v3d_vali_transport.c) and the Vali pipe loader
 * (src/gallium/auxiliary/pipe-loader/pipe_loader_vali.c).
 * mesa_vali_driver_choice_test.py builds and runs it.
 *
 * It also includes the lines of llvmpipe that set the number of worker
 * threads (THREAD_SOURCE), which the Python file cuts out of lp_screen.c.
 *
 * The stand-ins below take the place of the search through the device
 * manager, the IPC link and the software loader.
 */

#include TRANSPORT_SOURCE
#include LOADER_SOURCE

#include <stdio.h>

#define __CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
            exit(EXIT_FAILURE); \
        } \
    } while (0)

/** What the next search for the graphics driver answers: 0 or an errno. */
static int g_searchError;
/** What the next open behind the search answers: 0 or an errno. */
static int g_openError;
/** How often the software loader was asked for a device. */
static int g_softwareProbes;

static struct pipe_loader_device g_softwareDevice;

int
vali_find_driver(uint16_t protocol, uint64_t deadline, uuid_t* device, uuid_t* driver)
{
    __CHECK(protocol == SERVICE_CTT_GRAPHICS_ID);
    __CHECK(deadline != 0);
    if (g_searchError != 0) {
        errno = g_searchError;
        return -1;
    }
    *device = 7;
    *driver = 9;
    return 0;
}

gracht_client_t*
vali_link_connect(void* context)
{
    __CHECK(context == NULL);
    return (gracht_client_t*)&g_openError;
}

int
v3d_vali_deadline_after(uint64_t timeout_ns, uint64_t* deadline_ns)
{
    *deadline_ns = timeout_ns;
    return 0;
}

int
v3d_vali_timeout_until(uint64_t deadline_ns, uint32_t* timeout_ms)
{
    (void)deadline_ns;
    *timeout_ms = 0;
    return 0;
}

int
gracht_client_await_timeout(gracht_client_t* client, struct gracht_message_context* context,
                            unsigned int flags, uint32_t timeout_ms)
{
    (void)client;
    (void)context;
    (void)flags;
    (void)timeout_ms;
    return -1;
}

void
gracht_client_shutdown(gracht_client_t* client)
{
    (void)client;
}

// The real function takes the transport over, also when it fails.
int
v3d_vali_device_open_transport(const struct v3d_vali_transport* transport)
{
    transport->ops->close(transport->data);
    if (g_openError != 0) {
        errno = g_openError;
        return -1;
    }
    return 3;
}

// The Vali pipe loader creates the V3D screen through this descriptor.
const struct drm_driver_descriptor v3d_driver_descriptor;

void
pipe_loader_base_release(struct pipe_loader_device** dev)
{
    *dev = NULL;
}

bool
pipe_loader_sw_probe_dri(struct pipe_loader_device** dev, const struct drisw_loader_funcs* drisw_lf)
{
    __CHECK(drisw_lf != NULL);
    g_softwareProbes++;
    *dev = &g_softwareDevice;
    return true;
}

void
mesa_log(enum mesa_log_level level, const char* tag, const char* format, ...)
{
    (void)level;
    (void)tag;
    (void)format;
}

static bool
__ProbeSoftware(void)
{
    static const int           functions = 0;
    struct pipe_loader_device* device = NULL;
    int                        probes = g_softwareProbes;
    bool                       found;

    found = pipe_loader_vali_probe_sw(&device, (const struct drisw_loader_funcs*)&functions);
    __CHECK(found == (device == &g_softwareDevice));
    __CHECK(g_softwareProbes == probes + (found ? 1 : 0));
    return found;
}

static void
__TestNoDevice(void)
{
    // eglInitialize searches three times before it asks for the software renderer.
    g_searchError = ENODEV;
    for (int i = 0; i < 3; i++) {
        __CHECK(v3d_vali_device_open() == -1);
        __CHECK(errno == ENODEV);
    }
    __CHECK(!v3d_vali_driver_was_found());
    __CHECK(__ProbeSoftware());
}

static void
__TestDeviceFailed(void)
{
    // The driver is there but refuses the session. That is no reason to draw
    // with the CPU.
    g_searchError = 0;
    g_openError = EIO;
    __CHECK(v3d_vali_device_open() == -1);
    __CHECK(v3d_vali_driver_was_found());
    __CHECK(!__ProbeSoftware());

    // A device that does not support what Mesa needs answers ENODEV as well.
    g_openError = ENODEV;
    __CHECK(v3d_vali_device_open() == -1);
    __CHECK(!__ProbeSoftware());

    // The driver ended after it was found once.
    g_searchError = ENODEV;
    __CHECK(v3d_vali_device_open() == -1);
    __CHECK(!__ProbeSoftware());
}

static void
__TestDeviceWorks(void)
{
    g_searchError = 0;
    g_openError = 0;
    __CHECK(v3d_vali_device_open() == 3);
    __CHECK(!__ProbeSoftware());
}

struct __Screen {
    unsigned int num_threads;
};

struct __CpuCaps {
    int nr_cpus;
};

__attribute__((unused)) static const struct __CpuCaps*
util_get_cpu_caps(void)
{
    static const struct __CpuCaps caps = { 4 };
    return &caps;
}

static void
__TestThreads(void)
{
    struct __Screen  screenStorage = { 99 };
    struct __Screen* screen = &screenStorage;

#include THREAD_SOURCE
    __CHECK(screen->num_threads == 0);
}

int
main(void)
{
    __TestThreads();
    __TestNoDevice();
    __TestDeviceFailed();
    __TestDeviceWorks();
    printf("mesa_vali_driver_choice_test: PASS\n");
    return EXIT_SUCCESS;
}
