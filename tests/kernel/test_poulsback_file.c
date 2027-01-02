// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A DRM file's driver state on CPU stand-ins (file-mocks): open creates one address space
 * and one context table and numbers the file, a failed half frees the other, close
 * releases both once, after the file's video client, the accessors read nothing from an
 * unopened file, and the metrics lines name each file's client by the id the transition
 * records use. The address space, context table, BO usage and queue counts are this suite's
 * own stand-ins, which count what the file holds. */
#include "../../kernel/engine/poulsback_file.c"

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "file check %u line %d: %s\n", checks, __LINE__, #x);                  \
        }                                                                                          \
    } while (0)

struct poulsback_vm {
    int refs;
};
struct poulsback_exec_file {
    int live;
};
static bool vm_fail, exec_fail, debug_mmu;
static int vms_live, execs_live;
static const struct poulsback_gpu gpu;
struct poulsback_vm *poulsback_vm_create(const struct poulsback_gpu *core)
{
    struct poulsback_vm *vm;
    CHECK(core == &gpu);
    if (vm_fail)
        return NULL;
    vm = calloc(1, sizeof(*vm));
    vm->refs = 1;
    vms_live++;
    return vm;
}
const struct poulsback_gpu *poulsback_sgx_gpu(struct drm_device *d)
{
    (void)d;
    return &gpu;
}
void poulsback_vm_put(struct poulsback_vm *vm)
{
    if (vm && !--vm->refs) {
        vms_live--;
        free(vm);
    }
}
/* The file's video client as its close finds it, and the address spaces then live. */
static struct poulsback_video_file *video_closed;
static unsigned vms_at_video_close;
void poulsback_video_file_close(struct drm_file *file)
{
    video_closed = poulsback_file_video(file);
    vms_at_video_close = vms_live;
}
struct poulsback_exec_file *poulsback_exec_file_create(void)
{
    if (exec_fail)
        return NULL;
    execs_live++;
    return calloc(1, sizeof(struct poulsback_exec_file));
}
void poulsback_exec_file_destroy(struct poulsback_exec_file *exec)
{
    if (exec) {
        execs_live--;
        free(exec);
    }
}
void poulsback_exec_file_queued(struct poulsback_exec_file *exec, u32 *queued3d, u32 *queued2d)
{
    (void)exec;
    *queued3d = 3;
    *queued2d = 2;
}
void poulsback_bo_file_usage(struct drm_file *file, u64 *bytes, u32 *objects, u32 *pinned_pages)
{
    (void)file;
    *bytes = 8192;
    *objects = 2;
    *pinned_pages = 1;
}
bool poulsback_debug_on(u32 categories)
{
    return debug_mmu && (categories & POULSBACK_DEBUG_MMU);
}

static struct drm_device dev;
static struct pid client_pid = {.nr = 77};

static bool clean(void)
{
    return !vms_live && !execs_live && !mock_allocs;
}

static void test_open_close(void)
{
    struct drm_file a = {.pid = &client_pid}, b = {.pid = &client_pid};
    u32 first;
    struct poulsback_code_page *code;
    struct poulsback_video_file *video = (struct poulsback_video_file *)&first; /* a token */
    CHECK(!poulsback_file_vm(NULL) && !poulsback_file_exec(NULL) && !poulsback_file_video(NULL));
    CHECK(!poulsback_file_vm(&a) && !poulsback_file_exec(&a) && !poulsback_file_video(&a));
    debug_mmu = true;
    CHECK(poulsback_file_open(&dev, &a) == 0 && a.driver_priv);
    debug_mmu = false;
    CHECK(vms_live == 1 && execs_live == 1 && mock_allocs == 1);
    CHECK(poulsback_file_vm(&a) && poulsback_file_exec(&a));
    first = ((struct poulsback_file *)a.driver_priv)->id;
    /* A second open of the same file is refused and changes nothing. */
    CHECK(poulsback_file_open(&dev, &a) == -EINVAL && mock_warnings == 1 && vms_live == 1);
    /* Each file has its own space, table and number. */
    CHECK(poulsback_file_open(&dev, &b) == 0);
    CHECK(poulsback_file_vm(&b) != poulsback_file_vm(&a));
    CHECK(poulsback_file_exec(&b) != poulsback_file_exec(&a));
    CHECK(((struct poulsback_file *)b.driver_priv)->id == first + 1);
    /* Its own page for checked code: none until the first write makes it, gone at close. */
    code = poulsback_file_code_page(&a);
    CHECK(code != poulsback_file_code_page(&b) && !code->words && !code->lock.held);
    code->words = kzalloc(4096, GFP_KERNEL);
    CHECK(mock_allocs == 3);
    /* Its video client: none before the first use, its own, still found by its close. */
    CHECK(!poulsback_file_video(&a));
    poulsback_file_set_video(&a, video);
    CHECK(poulsback_file_video(&a) == video && !poulsback_file_video(&b));
    poulsback_file_close(&dev, &a);
    CHECK(video_closed == video && vms_at_video_close == 2 && !poulsback_file_video(&a));
    CHECK(mock_allocs == 1);
    CHECK(!a.driver_priv && !poulsback_file_vm(&a) && vms_live == 1 && execs_live == 1);
    poulsback_file_close(&dev, &a);
    CHECK(vms_live == 1 && execs_live == 1);
    poulsback_file_close(&dev, &b);
    CHECK(clean());
}

static void test_open_failures(void)
{
    struct drm_file f = {.pid = &client_pid};
    mock_alloc_fail = true;
    CHECK(poulsback_file_open(&dev, &f) == -ENOMEM && !f.driver_priv);
    mock_alloc_fail = false;
    CHECK(clean());
    /* Either half failing frees the other half and the file's state. */
    vm_fail = true;
    CHECK(poulsback_file_open(&dev, &f) == -ENOMEM && !f.driver_priv && clean());
    vm_fail = false;
    exec_fail = true;
    CHECK(poulsback_file_open(&dev, &f) == -ENOMEM && !f.driver_priv && clean());
    exec_fail = false;
    CHECK(poulsback_file_open(&dev, &f) == 0);
    poulsback_file_close(&dev, &f);
    CHECK(clean());
}

static void test_metrics(void)
{
    struct drm_file server = {.pid = &client_pid}, client = {.pid = &client_pid};
    static struct seq_file m;
    char line[96], block[320];
    u32 id;
    dev.filelist.next = dev.filelist.prev = &dev.filelist;
    CHECK(poulsback_file_open(&dev, &server) == 0 && poulsback_file_open(&dev, &client) == 0);
    list_add_tail(&server.lhead, &dev.filelist);
    list_add_tail(&client.lhead, &dev.filelist);
    /* The client that created a context names its file; the other file keeps its opener. */
    poulsback_file_note_client(&client);
    poulsback_file_metrics(&m, &dev);
    CHECK(!dev.filelist_mutex.held && !mock_rcu_depth);
    /* The transition records' file ids are these. */
    id = poulsback_file_id(&server);
    CHECK(id && id != poulsback_file_id(&client));
    snprintf(line, sizeof(line), "client.%u.pid 77\nclient.%u.comm \n", id, id);
    CHECK(strstr(m.buf, line) != NULL);
    id = poulsback_file_id(&client);
    /* The client's whole block, from its BO usage and queue counts. */
    snprintf(block, sizeof(block),
             "client.%u.pid 4321\nclient.%u.comm glxgears\nclient.%u.bo_bytes 8192\n"
             "client.%u.bo_objects 2\nclient.%u.display_pinned_pages 1\n"
             "client.%u.queued_3d 3\nclient.%u.queued_2d 2\n",
             id, id, id, id, id, id, id);
    CHECK(strstr(m.buf, block) != NULL);
    poulsback_file_close(&dev, &server);
    poulsback_file_close(&dev, &client);
    CHECK(clean());
}

int main(void)
{
    test_open_close();
    test_open_failures();
    test_metrics();
    printf("file: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
