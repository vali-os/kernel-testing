/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_FIXTURE_H__
#define __GRAPHICS_V3D_FIXTURE_H__
#include "v3d_double.h"

/** A command list job together with the arrays it points to. Do not copy it. */
struct GraphicsV3dTestJob {
    struct GraphicsJobAccess     Accesses[GRAPHICS_TEST_JOB_ENTRIES];
    struct GraphicsObjectRef     BinningDependencies[GRAPHICS_TEST_JOB_ENTRIES];
    struct GraphicsObjectRef     RenderingDependencies[GRAPHICS_TEST_JOB_ENTRIES];
    struct GraphicsV3dSubmission Submission;
};

/** @brief Start an empty command list job with an ID and a context. */
void
GraphicsV3dTestJobInit(
    _Out_   struct GraphicsV3dTestJob*      job,
    _In_    uint64_t                        requestId,
    _In_    const struct GraphicsObjectRef* context);

/** @brief Append one access to the job. */
void
GraphicsV3dTestJobAccess(
    _InOut_ struct GraphicsV3dTestJob*      job,
    _In_    const struct GraphicsObjectRef* object,
    _In_    enum GraphicsAccessMode         mode);

/**
 * @brief Set a command list that starts and ends in one mapping.
 * @param mapping The mapping, or NULL to make the list absent.
 * @param offset Offset of the first command.
 * @param length Bytes from the first command to the end.
 */
void
GraphicsV3dTestSetList(
    _Out_   struct GraphicsV3dList*         list,
    _In_    const struct GraphicsObjectRef* mapping,
    _In_    uint64_t                        offset,
    _In_    uint64_t                        length);

/**
 * @brief Set a tile range.
 * @param mapping The mapping, or NULL to make the range absent.
 */
void
GraphicsV3dTestSetRange(
    _Out_   struct GraphicsV3dRange*        range,
    _In_    const struct GraphicsObjectRef* mapping,
    _In_    uint64_t                        offset,
    _In_    uint64_t                        length);

/** @brief Make the binning list and the tile ranges of a job absent. */
void
GraphicsV3dTestNoBinning(
    _InOut_ struct GraphicsV3dTestJob* job);

/** @brief Make the job wait for a completion before binning. */
void
GraphicsV3dTestJobWaitBeforeBinning(
    _InOut_ struct GraphicsV3dTestJob*      job,
    _In_    const struct GraphicsObjectRef* completion);

/** @brief Make the job wait for a completion before rendering. */
void
GraphicsV3dTestJobWaitBeforeRendering(
    _InOut_ struct GraphicsV3dTestJob*      job,
    _In_    const struct GraphicsObjectRef* completion);

/** @brief Submit the job for a client. @return The submission status. */
oserr_t
GraphicsV3dTestSubmit(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsV3d*        extension,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsV3dTestJob* job,
    _Out_   struct GraphicsObjectRef*        completionOut);

/** @brief The GPU address of a mapping. */
uint64_t
GraphicsV3dTestMappingAddress(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  mapping);

/**
 * The mappings of a typical command list job. Each one maps its own buffer of
 * GRAPHICS_V3D_SCENE_BYTES bytes.
 * Commands: Holds the binning list at offset 0 and the rendering list at
 *           GRAPHICS_V3D_SCENE_RENDERING, each GRAPHICS_V3D_SCENE_LIST_BYTES
 *           long. The job reads it.
 * TileAllocation, TileState: The tile memory. The job writes it.
 * Target: A render target that the command lists reach. The job writes it.
 */
struct GraphicsV3dScene {
    struct GraphicsObjectRef Buffers[4];
    struct GraphicsObjectRef Commands;
    struct GraphicsObjectRef TileAllocation;
    struct GraphicsObjectRef TileState;
    struct GraphicsObjectRef Target;
};

#define GRAPHICS_V3D_SCENE_BYTES 1024U
#define GRAPHICS_V3D_SCENE_LIST_BYTES 256U
#define GRAPHICS_V3D_SCENE_RENDERING 512U

/**
 * @brief Create the four buffers and mappings of a scene for a client.
 * @param firstId First creation ID to use for buffers and for mappings. The
 *                next three are used too.
 */
void
GraphicsV3dTestCreateScene(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         firstId,
    _Out_   struct GraphicsV3dScene*         sceneOut);

/**
 * @brief Build the typical job of a scene: a binning list, a rendering list,
 *        the tile memory, and the four mappings as accesses (Commands read,
 *        the others write).
 */
void
GraphicsV3dTestSceneJob(
    _In_    const struct GraphicsV3dScene*  scene,
    _In_    uint64_t                        requestId,
    _In_    const struct GraphicsObjectRef* context,
    _Out_   struct GraphicsV3dTestJob*      job);
#endif
