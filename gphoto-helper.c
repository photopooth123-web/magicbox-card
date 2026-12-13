/*
 * gphoto-helper - bridge between the app and libgphoto2.
 * Protocol (one command per line):
 *   LIST            -> one line per camera "CAM <port>\t<model>", then "END"
 *                      (or "ERR ..." if detection fails)
 *   INIT [port]     -> OK <camera name> | ERR <reason>
 *                      With a port from LIST (e.g. "usb:001,005") only that camera is opened.
 *                      Without a port the first camera libgphoto2 finds is opened.
 *   LIVEON          -> OK
 *   LIVEOFF         -> OK
 *   FRAME <path>    -> OK | ERR ...
 *   SHOOT <path>    -> OK | ERR ...
 *   QUIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <strings.h>
#include <gphoto2/gphoto2.h>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#include <windows.h>
#define SLEEP_MS(ms) Sleep(ms)
#else
#include <unistd.h>
#define SLEEP_MS(ms) usleep((ms) * 1000)
#endif

static Camera *cam = NULL;
static GPContext *ctx = NULL;
static int inited = 0;

static void reply(const char *fmt, const char *a)
{
    if (a) printf(fmt, a); else fputs(fmt, stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

static void reply_err(const char *what, int rc)
{
    char buf[512];
    snprintf(buf, sizeof buf, "ERR %s %d %s", what, rc, gp_result_as_string(rc));
    for (char *p = buf; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    reply("%s", buf);
}

static int save_bytes(const char *path, const char *data, unsigned long size)
{
    char tmp[4096];
    if (!path || !*path || !data || size == 0) return 0;
    int written = snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (written < 0 || (size_t)written >= sizeof tmp) return 0;

    FILE *f = fopen(tmp, "wb");
    if (!f) {
        fprintf(stderr, "DEBUG save: cannot open output path\n");
        return 0;
    }
    size_t w = fwrite(data, 1, size, f);
    int close_rc = fclose(f);
    if (w != size || close_rc != 0) {
        remove(tmp);
        fprintf(stderr, "DEBUG save: failed writing output file\n");
        return 0;
    }
#ifdef _WIN32
    remove(path);
#endif
    if (rename(tmp, path) != 0) {
        remove(tmp);
        fprintf(stderr, "DEBUG save: cannot rename temporary output file\n");
        return 0;
    }
    return 1;
}

static int is_jpeg_name(const char *n)
{
    if (!n) return 0;
    size_t l = strlen(n);
    if (l < 4) return 0;
    const char *e = n + l - 4;
    if (!strcasecmp(e, ".jpg")) return 1;
    return l >= 5 && !strcasecmp(n + l - 5, ".jpeg");
}

/* Fills the three libgphoto2 lists with every camera that can be detected.
 * The caller frees them with free_detect_lists(), even when this returns an error. */
static int detect_all(GPContext *context, GPPortInfoList **ports,
                      CameraAbilitiesList **abilities, CameraList **found)
{
    int rc = gp_port_info_list_new(ports);
    if (rc < GP_OK) return rc;
    rc = gp_port_info_list_load(*ports);
    if (rc < GP_OK) return rc;
    rc = gp_abilities_list_new(abilities);
    if (rc < GP_OK) return rc;
    rc = gp_abilities_list_load(*abilities, context);
    if (rc < GP_OK) return rc;
    rc = gp_list_new(found);
    if (rc < GP_OK) return rc;
    return gp_abilities_list_detect(*abilities, *ports, *found, context);
}

static void free_detect_lists(GPPortInfoList *ports, CameraAbilitiesList *abilities, CameraList *found)
{
    if (found) gp_list_free(found);
    if (abilities) gp_abilities_list_free(abilities);
    if (ports) gp_port_info_list_free(ports);
}

/* LIST: prints every camera that libgphoto2 can see, as "CAM <port>\t<model>", then END. */
static void do_list(void)
{
    GPContext *lctx = gp_context_new();
    GPPortInfoList *ports = NULL;
    CameraAbilitiesList *abilities = NULL;
    CameraList *found = NULL;
    if (!lctx) { reply("ERR context", NULL); return; }

    int rc = detect_all(lctx, &ports, &abilities, &found);
    if (rc < GP_OK) {
        reply_err("detect", rc);
    } else {
        int n = gp_list_count(found);
        for (int i = 0; i < n; i++) {
            const char *model = NULL, *port = NULL;
            if (gp_list_get_name(found, i, &model) < GP_OK) continue;
            if (gp_list_get_value(found, i, &port) < GP_OK) continue;
            if (!model || !port) continue;
            printf("CAM %s\t%s\n", port, model);
        }
        reply("END", NULL);
    }
    free_detect_lists(ports, abilities, found);
    gp_context_unref(lctx);
}

/* Gives camera c the model and the USB port that LIST reports for port_path. */
static int select_port(Camera *c, GPContext *context, const char *port_path)
{
    GPPortInfoList *ports = NULL;
    CameraAbilitiesList *abilities = NULL;
    CameraList *found = NULL;
    CameraAbilities ab;
    GPPortInfo info;
    const char *model = NULL;
    int rc, n, i, ab_index, port_index;

    rc = detect_all(context, &ports, &abilities, &found);
    if (rc < GP_OK) goto done;

    n = gp_list_count(found);
    for (i = 0; i < n && !model; i++) {
        const char *port = NULL, *name = NULL;
        if (gp_list_get_value(found, i, &port) == GP_OK && port && !strcmp(port, port_path)
            && gp_list_get_name(found, i, &name) == GP_OK)
            model = name;
    }
    if (!model) { rc = GP_ERROR_MODEL_NOT_FOUND; goto done; }

    ab_index = gp_abilities_list_lookup_model(abilities, model);
    if (ab_index < GP_OK) { rc = ab_index; goto done; }
    rc = gp_abilities_list_get_abilities(abilities, ab_index, &ab);
    if (rc < GP_OK) goto done;
    rc = gp_camera_set_abilities(c, ab);
    if (rc < GP_OK) goto done;

    port_index = gp_port_info_list_lookup_path(ports, port_path);
    if (port_index < GP_OK) { rc = port_index; goto done; }
    rc = gp_port_info_list_get_info(ports, port_index, &info);
    if (rc < GP_OK) goto done;
    rc = gp_camera_set_port_info(c, info);

done:
    free_detect_lists(ports, abilities, found);
    return rc;
}

static void do_init(const char *port)
{
    if (cam) { reply("OK already", NULL); return; }
    ctx = gp_context_new();
    if (!ctx) { reply("ERR context", NULL); return; }

    int rc = gp_camera_new(&cam);
    if (rc < GP_OK) {
        cam = NULL;
        reply_err("new", rc);
        return;
    }
    if (port && *port) {
        rc = select_port(cam, ctx, port);
        if (rc < GP_OK) {
            gp_camera_free(cam); cam = NULL;
            reply_err("selectport", rc);
            return;
        }
    }
    rc = gp_camera_init(cam, ctx);
    if (rc == GP_ERROR_MODEL_NOT_FOUND || rc == GP_ERROR_IO_USB_FIND) {
        gp_camera_free(cam); cam = NULL;
        reply("ERR nocamera", NULL);
        return;
    }
    if (rc == GP_ERROR_IO_USB_CLAIM || rc == GP_ERROR_IO_LOCK) {
        gp_camera_free(cam); cam = NULL;
        reply_err("opensession busy", rc);
        return;
    }
    if (rc < GP_OK) {
        gp_camera_free(cam); cam = NULL;
        reply_err("opensession", rc);
        return;
    }
    inited = 1;
    CameraAbilities ab;
    char name[256] = "Canon EOS";
    if (gp_camera_get_abilities(cam, &ab) == GP_OK && ab.model[0])
        snprintf(name, sizeof name, "%s", ab.model);
    reply("OK %s", name);
}

static void do_frame(const char *path)
{
    if (!cam) { reply("ERR notinit", NULL); return; }
    if (!path || !*path) { reply("ERR missing frame path", NULL); return; }

    CameraFile *file = NULL;
    const char *data = NULL;
    unsigned long size = 0;
    int rc = gp_file_new(&file);
    if (rc < GP_OK) { reply_err("file", rc); return; }
    rc = gp_camera_capture_preview(cam, file, ctx);
    if (rc < GP_OK) { gp_file_free(file); reply_err("evf", rc); return; }
    rc = gp_file_get_data_and_size(file, &data, &size);
    if (rc < GP_OK) {
        gp_file_free(file);
        reply_err("frame data", rc);
        return;
    }
    if (!save_bytes(path, data, size)) {
        gp_file_free(file);
        reply("ERR frame save failed", NULL);
        return;
    }
    gp_file_free(file);
    reply("OK", NULL);
}

/* Download folder/name from the camera into path. */
static int fetch_file(const CameraFilePath *cp, const char *path)
{
    if (!cp || !path || !*path) {
        fprintf(stderr, "DEBUG fetch: missing camera file or output path\n");
        return 0;
    }

    CameraFile *file = NULL;
    const char *data = NULL;
    unsigned long size = 0;

    int rc = gp_file_new(&file);
    if (rc < GP_OK) {
        fprintf(stderr, "DEBUG gp_file_new: %s\n", gp_result_as_string(rc));
        return 0;
    }

    rc = gp_camera_file_get(cam, cp->folder, cp->name,
                            GP_FILE_TYPE_NORMAL, file, ctx);
    if (rc < GP_OK) {
        fprintf(stderr, "DEBUG file_get (%s/%s): %s\n",
                cp->folder, cp->name, gp_result_as_string(rc));
        gp_file_free(file);
        return 0;
    }

    rc = gp_file_get_data_and_size(file, &data, &size);
    if (rc < GP_OK) {
        fprintf(stderr, "DEBUG get_data: %s\n", gp_result_as_string(rc));
        gp_file_free(file);
        return 0;
    }

    if (!save_bytes(path, data, size)) {
        fprintf(stderr, "DEBUG save_bytes failed\n");
        gp_file_free(file);
        return 0;
    }

    gp_file_free(file);
    /* Preserve the image on the camera until download is verified. */
    return 1;
}

static void do_shoot(const char *path)
{
    if (!cam) { reply("ERR notinit", NULL); return; }
    if (!path || !*path) {
        reply("ERR missing shoot path", NULL);
        return;
    }

    CameraFilePath cp;
    memset(&cp, 0, sizeof cp);
    int rc = gp_camera_capture(cam, GP_CAPTURE_IMAGE, &cp, ctx);
    if (rc < GP_OK) { reply_err("takepicture", rc); return; }

    CameraFilePath jpg;
    int have_jpg = 0;
    if (is_jpeg_name(cp.name)) { jpg = cp; have_jpg = 1; }

    if (!have_jpg) {
        for (int i = 0; i < 12 && !have_jpg; i++) {
            CameraEventType t;
            void *d = NULL;
            int r = gp_camera_wait_for_event(cam, 500, &t, &d, ctx);
            if (r < GP_OK) break;
            if (t == GP_EVENT_FILE_ADDED && d) {
                CameraFilePath *p = (CameraFilePath *)d;
                if (is_jpeg_name(p->name)) {
                    jpg = *p;
                    have_jpg = 1;
                }
            }
            if (d) free(d);
        }
    }
    if (!have_jpg) jpg = cp;

    if (!fetch_file(&jpg, path)) {
        char msg[1600];
        snprintf(msg, sizeof msg,
                 "ERR download failed folder=%s name=%s (see debug output)",
                 jpg.folder, jpg.name);
        reply("%s", msg);
        return;
    }
    reply("OK", NULL);
}

static void cleanup(void)
{
    if (cam) { gp_camera_exit(cam, ctx); gp_camera_free(cam); cam = NULL; }
    if (ctx) { gp_context_unref(ctx); ctx = NULL; }
}

int main(void)
{
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    setvbuf(stdout, NULL, _IONBF, 0);
    char line[8192];
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' '))
            line[--n] = 0;

        char *arg = strchr(line, ' ');
        if (arg) { *arg++ = 0; while (*arg == ' ') arg++; }
        else arg = line + n;

        if (!strcmp(line, "LIST")) do_list();
        else if (!strcmp(line, "INIT")) do_init(arg);
        else if (!strcmp(line, "LIVEON")) reply(cam ? "OK" : "ERR notinit", NULL);
        else if (!strcmp(line, "LIVEOFF")) reply("OK", NULL);
        else if (!strcmp(line, "FRAME")) do_frame(arg);
        else if (!strcmp(line, "SHOOT")) do_shoot(arg);
        else if (!strcmp(line, "QUIT")) break;
        else reply("ERR unknown command", NULL);
    }
    cleanup();
    return 0;
}
