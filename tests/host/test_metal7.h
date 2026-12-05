/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the plain C that GPU family Metal3 brought to the Metal driver (docs/HOW-IT-WORKS.md section 8,
 * "Metal 3"), on modules the translator made (spirv_probe4.h):
 *
 *   axm_tess.h     what a tessellation evaluation stage reads; the vertex and the control stage made for it, which
 *                  must be modules this driver's own scan reads; the evaluation stage fitted to a pipeline; and
 *                  what a plan is refused for
 *   axm_mesh.h     what a mesh has, from the vertex function of its lowering; a kernel made a mesh stage and a task
 *                  stage; a fragment function's inputs marked as a primitive's; and what is refused
 *   axm_spirv.h, axm_bind.h   an acceleration structure as an argument, and the instances' user IDs
 *
 * Every function that reads a module is also handed the module cut short at every word and with words changed: it
 * must answer, never read beyond what it was given (the sanitizers watch).
 *
 * Included by test_core.c after test_metal6.h.
 */
#include "axm_mesh.h"
#include "spirv_probe4.h"

/* How many instructions of a module have this opcode, and (if `word` is not ~0) that word as their operand `at`. */
static unsigned int m7_count(const uint32_t *w, size_t bytes, uint32_t opcode, unsigned int at, uint32_t word)
{
    unsigned int n = 0;

    for (size_t i = 5; i < bytes / 4;) {
        const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;

        if (!len || i + len > bytes / 4)
            break;
        if (op == opcode && (word == ~0u || (at < len && w[i + at] == word)))
            n++;
        i += len;
    }
    return n;
}

static void m7_plan(struct axm_tess_plan *plan)
{
    char err[200] = "";

    memset(plan, 0, sizeof(*plan));
    CHECK(axm_tess_scan(spirv_probe_patch, sizeof(spirv_probe_patch), &plan->iface, err, sizeof(err)) == 0);
    plan->points = 4;
    plan->domain = AXM_TESS_QUAD;
    plan->partition = AXM_TESS_INTEGER;
    plan->step = AXM_TESS_STEP_PATCH;
    plan->max_factor = 16;
    /* the control points' two attributes come through the vertex stage; the patch's one from a buffer */
    plan->forwarded = 3;
    plan->ndata = 1;
    plan->data[0].location = 2;
    plan->data[0].format = 28;          /* MTLVertexFormatFloat */
    plan->data[0].buffer = 0;
    plan->data[0].offset = 8;
    plan->nbuffers = 1;
    plan->buffer[0].slot = 2;
    plan->buffer[0].stride = 16;
}

static void test_metal_tess(void)
{
    struct axm_tess_plan plan, bad;
    struct axm_spv_info info;
    char err[200] = "";
    size_t bytes = 0;
    uint32_t *m;

    m7_plan(&plan);
    /* what the evaluation stage reads */
    CHECK(plan.iface.nattrs == 3 && plan.iface.points == 4 && plan.iface.reads_patch && !plan.iface.patch_signed);
    for (uint32_t i = 0; i < plan.iface.nattrs; i++) {
        const struct axm_tess_attr *a = &plan.iface.attr[i];

        CHECK(a->comp == AXM_TESS_FLOAT && a->location <= 2 && a->patch == (a->location == 2) && a->n == (a->location == 2 ? 1 : 4));
    }
    CHECK(axm_tess_check(&plan, err, sizeof(err)) == 0);

    /* the vertex stage: a vertex module that reads and writes the two attributes, and writes the instance's number */
    CHECK((m = axm_tess_vertex_spv(&plan, &bytes)) != NULL);
    CHECK(spv_scan(m, bytes, &info) == 0 && info.model == AXM_MODEL_VERTEX && info.nvars == 0);
    CHECK(info.inputs == 3 && info.outputs == (3u | 1u << AXM_TESS_LOCATION) && info.float_inputs == 3);
    free(m);
    /* the control stage: buffers of its own set (the factors, the patch index buffer, one of data), push constants */
    CHECK((m = axm_tess_control_spv(&plan, &bytes)) != NULL);
    CHECK(spv_scan(m, bytes, &info) == 0 && info.model == 1 && info.push_constants && info.nvars == 3);
    for (uint32_t i = 0; i < info.nvars; i++)
        CHECK(info.vars[i].set == AXM_TESS_SET && info.vars[i].kind == AXM_SPV_STORAGE_BUFFER && info.vars[i].binding <= AXM_TESS_BIND_DATA);
    CHECK(m7_count(m, bytes, 16, 2, 26) == 1);              /* OpExecutionMode OutputVertices */
    CHECK(m7_count(m, bytes, 71, 2, 15) == 4);              /* Patch: the patch's attribute, its number, the two factor arrays */
    free(m);
    /* a power of two is worked out in the stage (FindUMsb); other partition modes leave it to the tessellator */
    CHECK(m7_count((m = axm_tess_control_spv(&plan, &bytes)), bytes, 12, 4, 75) == 0);
    free(m);
    plan.partition = AXM_TESS_POW2;
    CHECK(m7_count((m = axm_tess_control_spv(&plan, &bytes)), bytes, 12, 4, 75) == 6);
    free(m);
    /* a triangle has four factors, a scale multiplies each */
    plan.domain = AXM_TESS_TRIANGLE;
    plan.scaled = true;
    CHECK(m7_count((m = axm_tess_control_spv(&plan, &bytes)), bytes, 12, 4, 75) == 4 && m7_count(m, bytes, 133, 0, ~0u) == 4);
    free(m);
    m7_plan(&plan);

    /* the evaluation stage fitted: the spacing and the winding the pipeline says, and the patch's number read from
     * the control stage */
    CHECK(m7_count(spirv_probe_patch, sizeof(spirv_probe_patch), 71, 3, 7) == 1);      /* (BuiltIn PrimitiveId, as the translator made it) */
    static const struct { uint8_t partition; bool clockwise; uint32_t spacing, order; } fits[] = {
        { AXM_TESS_INTEGER, true, 1, 5 }, { AXM_TESS_POW2, false, 1, 4 }, { AXM_TESS_FRACTIONAL_ODD, true, 3, 5 },
        { AXM_TESS_FRACTIONAL_EVEN, false, 2, 4 },
    };
    for (unsigned int i = 0; i < sizeof(fits) / sizeof(fits[0]); i++) {
        plan.partition = fits[i].partition;
        plan.clockwise = fits[i].clockwise;
        CHECK((m = axm_tess_fit(spirv_probe_patch, sizeof(spirv_probe_patch), &plan, &bytes)) != NULL);
        CHECK(bytes == sizeof(spirv_probe_patch) + 3 * 4);
        CHECK(m7_count(m, bytes, 16, 2, fits[i].spacing) == 1 && m7_count(m, bytes, 16, 2, fits[i].order) == 1);
        CHECK(m7_count(m, bytes, 16, 2, 24) == 1);          /* (Quads, as it was) */
        CHECK(m7_count(m, bytes, 71, 3, 7) == 0 && m7_count(m, bytes, 71, 3, AXM_TESS_LOCATION) == 1);
        CHECK(spv_scan(m, bytes, &info) == 0 && info.model == AXM_MODEL_EVALUATION && (info.inputs & (1u << AXM_TESS_LOCATION)));
        free(m);
    }
    m7_plan(&plan);

    /* what a plan is refused for */
    bad = plan; bad.domain = 0;
    CHECK(axm_tess_check(&bad, err, sizeof(err)) < 0 && strstr(err, "neither a triangle nor a quad"));
    bad = plan; bad.points = 0;
    CHECK(axm_tess_check(&bad, err, sizeof(err)) < 0);
    bad = plan; bad.points = 33;
    CHECK(axm_tess_check(&bad, err, sizeof(err)) < 0);
    bad = plan; bad.points = 3;
    CHECK(axm_tess_check(&bad, err, sizeof(err)) < 0 && strstr(err, "another number of control points"));
    bad = plan; bad.nbuffers = AXM_TESS_DATA_MAX + 1;
    CHECK(axm_tess_check(&bad, err, sizeof(err)) < 0 && strstr(err, "more buffers"));
    bad = plan; bad.data[0].format = 3;         /* UChar4 */
    CHECK(axm_tess_check(&bad, err, sizeof(err)) < 0 && strstr(err, "attribute 2"));
    bad = plan; bad.data[0].offset = 6;
    CHECK(axm_tess_check(&bad, err, sizeof(err)) < 0 && strstr(err, "multiple of 4"));
    bad = plan; bad.buffer[0].stride = 10;
    CHECK(axm_tess_check(&bad, err, sizeof(err)) < 0);
    bad = plan; bad.data[0].buffer = 1;
    CHECK(axm_tess_check(&bad, err, sizeof(err)) < 0);
    /* every format a control stage reads, as the attribute's own kind and as another */
    static const uint8_t formats[] = { 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 25, 26, 27, 53 };
    for (unsigned int f = 0; f < sizeof(formats); f++)
        for (uint8_t comp = AXM_TESS_FLOAT; comp <= AXM_TESS_UINT; comp++) {
            bad = plan;
            bad.data[0].format = formats[f];
            for (uint32_t i = 0; i < bad.iface.nattrs; i++)
                if (bad.iface.attr[i].patch) {
                    bad.iface.attr[i].comp = comp;
                    bad.iface.attr[i].n = (uint8_t)(1 + f % 4);
                }
            CHECK(axm_tess_check(&bad, err, sizeof(err)) == 0);
            CHECK((m = axm_tess_control_spv(&bad, &bytes)) != NULL && spv_scan(m, bytes, &info) == 0);
            free(m);
        }

    /* a module cut short at any word, or with a word changed: an answer, and nothing read beyond it */
    for (size_t cut = 0; cut < sizeof(spirv_probe_patch); cut += 4) {
        struct axm_tess_iface iface;

        CHECK(axm_tess_scan(spirv_probe_patch, cut, &iface, err, sizeof(err)) < 0 || cut >= 5 * 4);
        m = axm_tess_fit(spirv_probe_patch, cut, &plan, &bytes);
        CHECK(m == NULL || bytes <= cut + 3 * 4);
        free(m);
    }
    {
        uint32_t *copy = malloc(sizeof(spirv_probe_patch));
        struct axm_tess_iface iface;

        CHECK(copy != NULL);
        for (size_t at = 0; copy && at < sizeof(spirv_probe_patch) / 4; at++)
            for (int k = 0; k < 3; k++) {
                memcpy(copy, spirv_probe_patch, sizeof(spirv_probe_patch));
                copy[at] = k == 0 ? 0 : k == 1 ? 0xffffffffu : copy[at] ^ 0x00010000u;
                (void)axm_tess_scan(copy, sizeof(spirv_probe_patch), &iface, err, sizeof(err));
                free(axm_tess_fit(copy, sizeof(spirv_probe_patch), &plan, &bytes));
            }
        free(copy);
    }
}

static void m7_mesh_plan(struct axm_mesh_plan *plan)
{
    char err[200] = "";

    memset(plan, 0, sizeof(*plan));
    plan->layout = (struct axm_mesh_layout){ .nv = 64, .np = 32, .k = 3, .vs = 32, .ps = 16, .idx_off = 2576, .block = 2960, .payload = 32 };
    plan->object = true;
    CHECK(axm_mesh_outputs(spirv_probe_mesh_vertex, sizeof(spirv_probe_mesh_vertex), plan, err, sizeof(err)) == 0);
}

static void test_metal_mesh(void)
{
    struct axm_mesh_plan plan, bad;
    struct axm_spv_info info;
    char err[200] = "";
    size_t bytes = 0;
    uint32_t *m;

    m7_mesh_plan(&plan);
    /* what a vertex and a primitive have, from the vertex function of the lowering */
    CHECK(plan.nvattrs == 1 && plan.npattrs == 1);
    CHECK(plan.vattr[0].location == 0 && plan.vattr[0].comp == AXM_TESS_FLOAT && plan.vattr[0].n == 4);
    CHECK(plan.pattr[0].location == 1 && plan.pattr[0].comp == AXM_TESS_FLOAT && plan.pattr[0].n == 4);

    /* the kernel as the translator made it: a compute module with the two buffers */
    CHECK(spv_scan(spirv_probe_mesh_kernel, sizeof(spirv_probe_mesh_kernel), &info) == 0 && info.model == AXM_MODEL_COMPUTE && info.nvars == 2);
    /* the mesh stage: the model, no buffer left, the stage's outputs said and written */
    CHECK((m = axm_mesh_fit(spirv_probe_mesh_kernel, sizeof(spirv_probe_mesh_kernel), &plan, false, 48, &bytes, err, sizeof(err))) != NULL);
    CHECK(spv_scan(m, bytes, &info) == 0 && info.model == 5365 && info.nvars == 0 && info.push_constants);
    CHECK((info.outputs & 3) == 3 && (info.spec_ids & 7) == 7);
    CHECK(m7_count(m, bytes, 17, 1, 5283) == 1);            /* OpCapability MeshShadingEXT */
    CHECK(m7_count(m, bytes, 5295, 0, ~0u) == 1);           /* OpSetMeshOutputsEXT */
    CHECK(m7_count(m, bytes, 16, 2, 26) == 1 && m7_count(m, bytes, 16, 2, 5270) == 1 && m7_count(m, bytes, 16, 2, 5298) == 1);
    CHECK(m7_count(m, bytes, 71, 2, 5271) == 2);            /* PerPrimitiveEXT: the indices, and what a primitive has */
    CHECK(m7_count(m, bytes, 224, 0, ~0u) == 3);            /* the threads wait for each other three times */
    /* (the kernel's twelve words of push constants begin where the stage was told) */
    CHECK(m7_count(m, bytes, 72, 4, 48) == 1 && m7_count(m, bytes, 72, 4, 44) == 0 && m7_count(m, bytes, 72, 4, 92) == 1);
    free(m);
    CHECK((m = axm_mesh_fit(spirv_probe_mesh_kernel, sizeof(spirv_probe_mesh_kernel), &plan, false, 0, &bytes, err, sizeof(err))) != NULL);
    CHECK(m7_count(m, bytes, 72, 4, 44) == 1 && m7_count(m, bytes, 72, 4, 92) == 0);
    free(m);
    /* lines and points */
    bad = plan; bad.layout.k = 2;
    CHECK((m = axm_mesh_fit(spirv_probe_mesh_kernel, sizeof(spirv_probe_mesh_kernel), &bad, false, 0, &bytes, err, sizeof(err))) != NULL);
    CHECK(m7_count(m, bytes, 16, 2, 5269) == 1 && m7_count(m, bytes, 71, 3, 5295) == 1);
    free(m);
    bad = plan; bad.layout.k = 1;
    CHECK((m = axm_mesh_fit(spirv_probe_mesh_kernel, sizeof(spirv_probe_mesh_kernel), &bad, false, 0, &bytes, err, sizeof(err))) != NULL);
    CHECK(m7_count(m, bytes, 16, 2, 27) == 1 && m7_count(m, bytes, 71, 3, 5294) == 1 && spv_scan(m, bytes, &info) == 0);
    free(m);

    /* the task stage: the model, no buffer left, and the grid and the payload handed on at its end */
    CHECK(spv_scan(spirv_probe_object_kernel, sizeof(spirv_probe_object_kernel), &info) == 0 && info.nvars == 2);
    CHECK((m = axm_mesh_fit(spirv_probe_object_kernel, sizeof(spirv_probe_object_kernel), &plan, true, 0, &bytes, err, sizeof(err))) != NULL);
    CHECK(spv_scan(m, bytes, &info) == 0 && info.model == 5364 && info.nvars == 0);
    CHECK(m7_count(m, bytes, 5294, 0, ~0u) == 1 && m7_count(m, bytes, 5295, 0, ~0u) == 0);     /* OpEmitMeshTasksEXT */
    CHECK(m7_count(m, bytes, 224, 0, ~0u) == 2);
    free(m);

    /* the fragment function: the input at a primitive's location is marked, the other is not */
    CHECK((m = axm_mesh_fragment(spirv_probe_mesh_fs, sizeof(spirv_probe_mesh_fs), 1u << 1, &bytes)) != NULL);
    CHECK(bytes == sizeof(spirv_probe_mesh_fs) + (8 + 3) * 4 && m7_count(m, bytes, 71, 2, 5271) == 1 && m7_count(m, bytes, 17, 1, 5283) == 1);
    CHECK(spv_scan(m, bytes, &info) == 0 && info.model == AXM_MODEL_FRAGMENT && info.inputs == 3);
    free(m);
    CHECK((m = axm_mesh_fragment(spirv_probe_mesh_fs, sizeof(spirv_probe_mesh_fs), 0, &bytes)) != NULL);
    CHECK(bytes == sizeof(spirv_probe_mesh_fs) && !memcmp(m, spirv_probe_mesh_fs, bytes));
    free(m);

    /* what is refused: a kernel that is none of a mesh function, a layout that cannot be, more values than the stage holds */
    CHECK(axm_mesh_fit(spirv_probe_rays, sizeof(spirv_probe_rays), &plan, false, 0, &bytes, err, sizeof(err)) == NULL && strstr(err, "not one the translator"));
    bad = plan; bad.layout.block = 2958;
    CHECK(axm_mesh_fit(spirv_probe_mesh_kernel, sizeof(spirv_probe_mesh_kernel), &bad, false, 0, &bytes, err, sizeof(err)) == NULL);
    bad = plan; bad.layout.k = 4;
    CHECK(axm_mesh_fit(spirv_probe_mesh_kernel, sizeof(spirv_probe_mesh_kernel), &bad, false, 0, &bytes, err, sizeof(err)) == NULL);
    bad = plan; bad.layout.idx_off = 2700;
    CHECK(axm_mesh_fit(spirv_probe_mesh_kernel, sizeof(spirv_probe_mesh_kernel), &bad, false, 0, &bytes, err, sizeof(err)) == NULL);
    bad = plan; bad.layout.vs = 16 * 18;
    CHECK(axm_mesh_outputs(spirv_probe_mesh_vertex, sizeof(spirv_probe_mesh_vertex), &bad, err, sizeof(err)) < 0 && strstr(err, "more than 16"));
    bad = plan; bad.layout.ps = 32;
    CHECK(axm_mesh_outputs(spirv_probe_mesh_vertex, sizeof(spirv_probe_mesh_vertex), &bad, err, sizeof(err)) < 0 && strstr(err, "another number"));

    /* modules cut short at any word, or with a word changed */
    for (size_t cut = 0; cut < sizeof(spirv_probe_mesh_kernel); cut += 4) {
        m = axm_mesh_fit(spirv_probe_mesh_kernel, cut, &plan, false, 48, &bytes, err, sizeof(err));
        free(m);
    }
    for (size_t cut = 0; cut < sizeof(spirv_probe_object_kernel); cut += 4)
        free(axm_mesh_fit(spirv_probe_object_kernel, cut, &plan, true, 0, &bytes, err, sizeof(err)));
    for (size_t cut = 0; cut < sizeof(spirv_probe_mesh_vertex); cut += 4) {
        bad = plan;
        (void)axm_mesh_outputs(spirv_probe_mesh_vertex, cut, &bad, err, sizeof(err));
    }
    for (size_t cut = 0; cut < sizeof(spirv_probe_mesh_fs); cut += 4)
        free(axm_mesh_fragment(spirv_probe_mesh_fs, cut, 3, &bytes));
    {
        uint32_t *copy = malloc(sizeof(spirv_probe_mesh_kernel));

        CHECK(copy != NULL);
        for (size_t at = 0; copy && at < sizeof(spirv_probe_mesh_kernel) / 4; at++)
            for (int k = 0; k < 3; k++) {
                memcpy(copy, spirv_probe_mesh_kernel, sizeof(spirv_probe_mesh_kernel));
                copy[at] = k == 0 ? 0 : k == 1 ? 0xffffffffu : copy[at] ^ 0x00010000u;
                free(axm_mesh_fit(copy, sizeof(spirv_probe_mesh_kernel), &plan, false, 48, &bytes, err, sizeof(err)));
            }
        free(copy);
    }
}

static void test_metal_rays(void)
{
    struct axm_spv_info info;
    struct axm_reflection refl;
    struct axm_bind_table t;
    char err[200] = "";
    unsigned int accel = 0, buffers = 0;

    /* what the module declares: the structure, the results, and the buffer of user IDs */
    CHECK(spv_scan(spirv_probe_rays, sizeof(spirv_probe_rays), &info) == 0 && info.model == AXM_MODEL_COMPUTE && info.nvars == 3);
    for (uint32_t i = 0; i < info.nvars; i++) {
        accel += info.vars[i].kind == AXM_SPV_ACCELERATION && info.vars[i].binding == 1;
        buffers += info.vars[i].kind == AXM_SPV_STORAGE_BUFFER && (info.vars[i].binding == 0 || info.vars[i].binding == AXM_BINDING_INSTANCE_IDS);
    }
    CHECK(accel == 1 && buffers == 2);
    /* the table: the structure at buffer index 1, the results at 0, the user IDs as the driver's own */
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_ACCELERATION, 1, 1);
    refl_add(&refl, AXM_RES_BUFFER, 0, 0);
    refl.dispatch = AXM_DISPATCH_THREADS_DYNAMIC;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 3 && t.buffers == 1u);
    CHECK(bind_at(&t, 1) && bind_at(&t, 1)->res == AXM_RES_ACCELERATION && bind_at(&t, 1)->slot == 1);
    CHECK(bind_at(&t, 0) && bind_at(&t, 0)->res == AXM_RES_BUFFER && bind_at(&t, 0)->slot == 0);
    CHECK(bind_at(&t, AXM_BINDING_INSTANCE_IDS) && bind_at(&t, AXM_BINDING_INSTANCE_IDS)->res == AXM_RES_INSTANCE_IDS);
    /* a reflection that says the structure is a buffer, or names none: refused */
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_BUFFER, 1, 1);
    refl_add(&refl, AXM_RES_BUFFER, 0, 0);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "disagree on what"));
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_BUFFER, 0, 0);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "does not name"));
    /* a structure at an index Metal has not */
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_ACCELERATION, 31, 1);
    refl_add(&refl, AXM_RES_BUFFER, 0, 0);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "beyond what Metal has"));
    /* binding 31 that the reflection does name is an argument like any other, and the module's must agree with it */
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_ACCELERATION, 1, 1);
    refl_add(&refl, AXM_RES_BUFFER, 0, 0);
    refl_add(&refl, AXM_RES_TEXTURE, 0, AXM_BINDING_INSTANCE_IDS);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "disagree on what"));
}
