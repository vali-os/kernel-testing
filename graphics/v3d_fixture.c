/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "v3d_fixture.h"
#include <assert.h>
#include <string.h>

void
GraphicsV3dTestJobInit(
    _Out_   struct GraphicsV3dTestJob*      job,
    _In_    uint64_t                        requestId,
    _In_    const struct GraphicsObjectRef* context)
{
    memset(job, 0, sizeof(*job));
    job->Submission.RequestId = requestId;
    job->Submission.Context = *context;
    job->Submission.Accesses = job->Accesses;
    job->Submission.BinningDependencies = job->BinningDependencies;
    job->Submission.RenderingDependencies = job->RenderingDependencies;
}

void
GraphicsV3dTestJobAccess(
    _InOut_ struct GraphicsV3dTestJob*      job,
    _In_    const struct GraphicsObjectRef* object,
    _In_    enum GraphicsAccessMode         mode)
{
    assert(job->Submission.AccessCount < GRAPHICS_TEST_JOB_ENTRIES);
    job->Accesses[job->Submission.AccessCount].Object = *object;
    job->Accesses[job->Submission.AccessCount].Mode = mode;
    job->Submission.AccessCount++;
}

void
GraphicsV3dTestSetList(
    _Out_   struct GraphicsV3dList*         list,
    _In_    const struct GraphicsObjectRef* mapping,
    _In_    uint64_t                        offset,
    _In_    uint64_t                        length)
{
    memset(list, 0, sizeof(*list));
    if (mapping == NULL) {
        return;
    }
    list->Start.Mapping = *mapping;
    list->Start.Offset = offset;
    list->End.Mapping = *mapping;
    list->End.Offset = offset + length;
}

void
GraphicsV3dTestSetRange(
    _Out_   struct GraphicsV3dRange*        range,
    _In_    const struct GraphicsObjectRef* mapping,
    _In_    uint64_t                        offset,
    _In_    uint64_t                        length)
{
    memset(range, 0, sizeof(*range));
    if (mapping == NULL) {
        return;
    }
    range->Mapping = *mapping;
    range->Offset = offset;
    range->Length = length;
}

void
GraphicsV3dTestNoBinning(
    _InOut_ struct GraphicsV3dTestJob* job)
{
    GraphicsV3dTestSetList(&job->Submission.Commands.Binning, NULL, 0, 0);
    GraphicsV3dTestSetRange(&job->Submission.Commands.TileAllocation, NULL, 0, 0);
    GraphicsV3dTestSetRange(&job->Submission.Commands.TileState, NULL, 0, 0);
}

void
GraphicsV3dTestJobWaitBeforeBinning(
    _InOut_ struct GraphicsV3dTestJob*      job,
    _In_    const struct GraphicsObjectRef* completion)
{
    assert(job->Submission.BinningDependencyCount < GRAPHICS_TEST_JOB_ENTRIES);
    job->BinningDependencies[job->Submission.BinningDependencyCount] = *completion;
    job->Submission.BinningDependencyCount++;
}

void
GraphicsV3dTestJobWaitBeforeRendering(
    _InOut_ struct GraphicsV3dTestJob*      job,
    _In_    const struct GraphicsObjectRef* completion)
{
    assert(job->Submission.RenderingDependencyCount < GRAPHICS_TEST_JOB_ENTRIES);
    job->RenderingDependencies[job->Submission.RenderingDependencyCount] = *completion;
    job->Submission.RenderingDependencyCount++;
}

oserr_t
GraphicsV3dTestSubmit(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsV3d*        extension,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsV3dTestJob* job,
    _Out_   struct GraphicsObjectRef*        completionOut)
{
    return GraphicsV3dSubmit(service, extension, &client->Caller, &client->Session,
        &job->Submission, completionOut);
}

uint64_t
GraphicsV3dTestMappingAddress(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  mapping)
{
    struct GraphicsMappingInfo info;

    assert(GraphicsMappingQuery(service, &client->Caller, &client->Session, mapping, &info) == OS_EOK);
    return info.Address;
}

void
GraphicsV3dTestCreateScene(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         firstId,
    _Out_   struct GraphicsV3dScene*         sceneOut)
{
    struct GraphicsObjectRef mappings[4];
    uint32_t                 i;

    for (i = 0; i < 4; i++) {
        sceneOut->Buffers[i] = GraphicsTestCreateBuffer(service, client, firstId + i,
            GRAPHICS_V3D_SCENE_BYTES, (uint8_t)i);
        mappings[i] = GraphicsTestMapBuffer(service, client, firstId + i, &sceneOut->Buffers[i]);
    }
    sceneOut->Commands = mappings[0];
    sceneOut->TileAllocation = mappings[1];
    sceneOut->TileState = mappings[2];
    sceneOut->Target = mappings[3];
}

void
GraphicsV3dTestSceneJob(
    _In_    const struct GraphicsV3dScene*  scene,
    _In_    uint64_t                        requestId,
    _In_    const struct GraphicsObjectRef* context,
    _Out_   struct GraphicsV3dTestJob*      job)
{
    GraphicsV3dTestJobInit(job, requestId, context);
    GraphicsV3dTestJobAccess(job, &scene->Commands, GraphicsAccessRead);
    GraphicsV3dTestJobAccess(job, &scene->TileAllocation, GraphicsAccessWrite);
    GraphicsV3dTestJobAccess(job, &scene->TileState, GraphicsAccessWrite);
    GraphicsV3dTestJobAccess(job, &scene->Target, GraphicsAccessWrite);
    GraphicsV3dTestSetList(&job->Submission.Commands.Binning, &scene->Commands, 0, GRAPHICS_V3D_SCENE_LIST_BYTES);
    GraphicsV3dTestSetList(&job->Submission.Commands.Rendering, &scene->Commands,
        GRAPHICS_V3D_SCENE_RENDERING, GRAPHICS_V3D_SCENE_LIST_BYTES);
    GraphicsV3dTestSetRange(&job->Submission.Commands.TileAllocation, &scene->TileAllocation,
        0, GRAPHICS_V3D_SCENE_BYTES);
    GraphicsV3dTestSetRange(&job->Submission.Commands.TileState, &scene->TileState, 0, GRAPHICS_V3D_SCENE_BYTES);
}
