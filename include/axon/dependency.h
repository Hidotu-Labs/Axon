#ifndef AXON_DEPENDENCY_H
#define AXON_DEPENDENCY_H

#include "axon/package.h"
#include "axon/repository.h"

#ifdef __cplusplus
extern "C" {
#endif

bool axon_package_satisfies(const axon_package_t *pkg, const char *dependency);
bool axon_dependency_installed(const axon_config_t *cfg, const char *dependency);

/* Reuse metadata across targets during a single resolution phase. */
typedef struct {
    axon_repo_mgr_t *mgr;
    axon_pkg_list_t *installed;
    axon_pkg_list_t *available;
    bool tried_exact_lookup;
} axon_resolver_t;

void axon_resolver_free(axon_resolver_t *resolver);
int axon_resolver_resolve(axon_resolver_t *resolver, const char *dependency,
                          axon_pkg_list_t *order);
bool axon_resolver_installed(axon_resolver_t *resolver, const char *dependency);

/* Resolves dependency tree for a package into resolution_order */
int axon_resolve_deps(axon_repo_mgr_t *mgr, const char *pkgname, axon_pkg_list_t *resolution_order);

/* Checks if package conflicts with any installed or staged packages */
int axon_check_conflicts(const axon_config_t *cfg, const axon_package_t *pkg, char ***conflicts, size_t *count);

#ifdef __cplusplus
}
#endif

#endif /* AXON_DEPENDENCY_H */
