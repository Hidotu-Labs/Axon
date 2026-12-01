#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "axon/database.h"
#include <dirent.h>
#include <search.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int (*ownership_visitor_t)(const char *path, const char *owner, void *data);

static int scan_directory(const char *db_dir, ownership_visitor_t visit, void *data) {
    DIR *dir = opendir(db_dir);
    if (!dir) return 0;

    int result = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char files_path[1024];
        snprintf(files_path, sizeof(files_path), "%s/%s/files", db_dir, de->d_name);
        FILE *fp = fopen(files_path, "r");
        if (!fp) continue;

        char line[1024];
        while (fgets(line, sizeof(line), fp)) {
            size_t l = strlen(line);
            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
            result = visit(line, de->d_name, data);
            if (result) break;
        }
        fclose(fp);
        if (result) break;
    }

    closedir(dir);
    return result;
}

static int scan_ownership(const axon_config_t *cfg, ownership_visitor_t visit, void *data) {
    char primary_local[512] = {0};
    if (cfg && cfg->db_path) {
        snprintf(primary_local, sizeof(primary_local), "%s/local", cfg->db_path);
        int result = scan_directory(primary_local, visit, data);
        if (result) return result;
    }

    const char *root = cfg && cfg->root_dir && strcmp(cfg->root_dir, "/") != 0 ? cfg->root_dir : "";
    char secondary_local[512];
    snprintf(secondary_local, sizeof(secondary_local), "%s/var/lib/pacman/local", root);
    if (strcmp(primary_local, secondary_local) == 0) {
        snprintf(secondary_local, sizeof(secondary_local), "%s/var/lib/axon/local", root);
    }
    if (strcmp(primary_local, secondary_local) == 0) return 0;
    return scan_directory(secondary_local, visit, data);
}

typedef struct {
    const char *path;
    char *owner;
} ownership_lookup_t;

static int find_owner(const char *path, const char *owner, void *data) {
    ownership_lookup_t *lookup = data;
    if (strcmp(path, lookup->path) != 0) return 0;
    lookup->owner = strdup(owner);
    return lookup->owner != NULL;
}

int axon_db_check_ownership(const axon_config_t *cfg, const char *filepath, char **owner_pkg) {
    if (!filepath || !owner_pkg) return -1;
    ownership_lookup_t lookup = {.path = filepath + (*filepath == '/')};
    scan_ownership(cfg, find_owner, &lookup);
    *owner_pkg = lookup.owner;
    return lookup.owner ? 0 : -1;
}

typedef struct {
    const char *path;
    const char *owner;
    char storage[];
} ownership_entry_t;

static int compare_paths(const void *left, const void *right) {
    const ownership_entry_t *a = left;
    const ownership_entry_t *b = right;
    return strcmp(a->path, b->path);
}

static int index_owner(const char *path, const char *owner, void *data) {
    axon_ownership_index_t *index = data;
    ownership_entry_t key = {.path = path};
    if (tfind(&key, &index->tree, compare_paths)) return 0;

    size_t path_size = strlen(path) + 1;
    size_t owner_size = strlen(owner) + 1;
    ownership_entry_t *entry = malloc(sizeof(*entry) + path_size + owner_size);
    if (!entry) return -1;
    entry->path = memcpy(entry->storage, path, path_size);
    entry->owner = memcpy(entry->storage + path_size, owner, owner_size);
    if (tsearch(entry, &index->tree, compare_paths)) return 0;
    free(entry);
    return -1;
}

void axon_ownership_index_free(axon_ownership_index_t *index) {
    if (index->tree) tdestroy(index->tree, free);
    *index = (axon_ownership_index_t){0};
}

int axon_ownership_index_lookup(axon_ownership_index_t *index, const axon_config_t *cfg,
                                const char *filepath, char **owner_pkg) {
    if (!index->attempted) {
        if (scan_ownership(cfg, index_owner, index) != 0) {
            axon_ownership_index_free(index);
        } else {
            index->ready = true;
        }
        index->attempted = true;
    }
    if (!index->ready) return axon_db_check_ownership(cfg, filepath, owner_pkg);

    ownership_entry_t key = {.path = filepath + (*filepath == '/')};
    ownership_entry_t **found = tfind(&key, &index->tree, compare_paths);
    *owner_pkg = found ? strdup((*found)->owner) : NULL;
    return *owner_pkg ? 0 : -1;
}
