#ifndef AXON_DATABASE_H
#define AXON_DATABASE_H

#include "axon/package.h"
#include "axon/config.h"
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Local database operations */
int axon_db_init(const axon_config_t *cfg);
bool axon_db_is_installed(const axon_config_t *cfg, const char *pkgname);
/* Exact package-name check that does not scan installed packages for Provides. */
bool axon_db_package_installed(const axon_config_t *cfg, const char *pkgname);
axon_package_t *axon_db_get_installed(const axon_config_t *cfg, const char *pkgname);
int axon_db_list_installed(const axon_config_t *cfg, axon_pkg_list_t *list);
int axon_db_record_install(const axon_config_t *cfg, const axon_package_t *pkg, const char **files, size_t file_count);
int axon_db_remove_package(const axon_config_t *cfg, const char *pkgname);
int axon_db_remove_package_ext(const axon_config_t *cfg, const char *pkgname, bool *out_mime_touched);
int axon_db_migrate_legacy(const axon_config_t *cfg);

/* File ownership */
typedef struct {
    void *tree;
    bool attempted;
    bool ready;
} axon_ownership_index_t;

void axon_ownership_index_free(axon_ownership_index_t *index);
int axon_ownership_index_lookup(axon_ownership_index_t *index, const axon_config_t *cfg,
                                const char *filepath, char **owner_pkg);

/* Reuse a zero-initialized ownership index across the pre-commit archive checks. */
int axon_archive_check_conflicts_indexed(const char *archive_path, const char *dest_dir,
                                       const char *pkgname, const axon_config_t *cfg,
                                       axon_ownership_index_t *index, FILE *manifest, char ***conflicts,
                                       size_t *out_count);

int axon_db_check_ownership(const axon_config_t *cfg, const char *filepath, char **owner_pkg);

#ifdef __cplusplus
}
#endif

#endif /* AXON_DATABASE_H */
