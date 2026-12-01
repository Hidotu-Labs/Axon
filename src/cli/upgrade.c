#include "cli.h"
#include "axon/repository.h"
#include "axon/database.h"
#include "axon/lifecycle.h"
#include "axon/color.h"
#include "runtime/runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void print_upgrade_usage(bool color) {
    if (color) {
        printf("%susage:%s  %saxon upg%s [%soptions%s] [%spackage...%s]\n\n",
               ANSI_BOLD, ANSI_RESET, ANSI_BOLD_CYAN, ANSI_RESET,
               ANSI_YELLOW, ANSI_RESET, ANSI_BOLD_WHITE, ANSI_RESET);
        printf("%soptions:%s\n", ANSI_BOLD_BLUE, ANSI_RESET);
        printf("    %s-y, --noconfirm%s     do not prompt for confirmation\n", ANSI_BOLD_CYAN, ANSI_RESET);
        printf("    %s--check, --dry-run%s  only check and list available upgrades\n", ANSI_BOLD_CYAN, ANSI_RESET);
        printf("    %s--overwrite%s         overwrite conflicting non-critical files\n", ANSI_BOLD_CYAN, ANSI_RESET);
        printf("    %s--keep-cache%s        keep downloaded package archive in cache\n", ANSI_BOLD_CYAN, ANSI_RESET);
        printf("    %s--no-scriptlets%s     skip package install/upgrade scripts\n", ANSI_BOLD_CYAN, ANSI_RESET);
        printf("    %s--no-hooks%s          skip transaction hooks\n", ANSI_BOLD_CYAN, ANSI_RESET);
        printf("    %s--cache-dir <path>%s  specify package cache directory\n", ANSI_BOLD_CYAN, ANSI_RESET);
        printf("    %s--parallel <num>%s    set maximum concurrent downloads (default: 5)\n", ANSI_BOLD_CYAN, ANSI_RESET);
        printf("    %s--root <path>%s       specify alternate installation root\n", ANSI_BOLD_CYAN, ANSI_RESET);
        printf("    %s-v, --verbose%s       display verbose download output\n", ANSI_BOLD_CYAN, ANSI_RESET);
        printf("    %s-h, --help%s          display this help message\n", ANSI_BOLD_CYAN, ANSI_RESET);
    } else {
        printf("usage:  axon upg [options] [package...]\n\n");
        printf("options:\n");
        printf("    -y, --noconfirm     do not prompt for confirmation\n");
        printf("    --check, --dry-run  only check and list available upgrades\n");
        printf("    --overwrite         overwrite conflicting non-critical files\n");
        printf("    --keep-cache        keep downloaded package archive in cache\n");
        printf("    --no-scriptlets     skip package install/upgrade scripts\n");
        printf("    --no-hooks          skip transaction hooks\n");
        printf("    --cache-dir <path>  specify package cache directory\n");
        printf("    --parallel <num>    set maximum concurrent downloads (default: 5)\n");
        printf("    --root <path>       specify alternate installation root\n");
        printf("    -v, --verbose       display verbose download output\n");
        printf("    -h, --help          display this help message\n");
    }
}

int cmd_upgrade(int argc, char **argv, const axon_config_t *cfg) {
    axon_config_t local_cfg = *cfg;
    bool noconfirm = false;
    bool check_only = false;
    bool overwrite = false;
    bool keep_cache = false;
    bool no_scriptlets = false;
    bool no_hooks = false;

    const char **filters = calloc((size_t)argc, sizeof(char *));
    size_t filter_count = 0;
    if (!filters) return 1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_upgrade_usage(cfg->color);
            free(filters);
            return 0;
        } else if (strcmp(argv[i], "-y") == 0 || strcmp(argv[i], "--noconfirm") == 0) {
            noconfirm = true;
        } else if (strcmp(argv[i], "--check") == 0 || strcmp(argv[i], "--dry-run") == 0) {
            check_only = true;
        } else if (strcmp(argv[i], "--overwrite") == 0) {
            overwrite = true;
        } else if (strcmp(argv[i], "--keep-cache") == 0) {
            keep_cache = true;
        } else if (strcmp(argv[i], "--no-scriptlets") == 0) {
            no_scriptlets = true;
        } else if (strcmp(argv[i], "--no-hooks") == 0) {
            no_hooks = true;
        } else if (strcmp(argv[i], "--cache-dir") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --cache-dir requires a path\n");
                free(filters);
                return 1;
            }
            local_cfg.cache_path = argv[++i];
        } else if (strcmp(argv[i], "--root") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --root requires a path\n");
                free(filters);
                return 1;
            }
            local_cfg.root_dir = argv[++i];
        } else if (strcmp(argv[i], "--parallel") == 0 || strcmp(argv[i], "-j") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: %s requires a number\n", argv[i]);
                free(filters);
                return 1;
            }
            int p = atoi(argv[++i]);
            local_cfg.parallel_downloads = (p > 0) ? p : 1;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            local_cfg.verbose = true;
        } else if (strcmp(argv[i], "--color") == 0 || strcmp(argv[i], "--color=always") == 0 ||
                   strcmp(argv[i], "--no-color") == 0 || strcmp(argv[i], "--color=never") == 0) {
            /* main already applied these display options. */
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "error: unknown or incomplete upg option: %s\n", argv[i]);
            free(filters);
            return 1;
        } else {
            filters[filter_count++] = argv[i];
        }
    }

    if (cfg->color) {
        printf("%s::%s %sChecking for system upgrades...%s\n",
               ANSI_BOLD_BLUE, ANSI_RESET, ANSI_BOLD, ANSI_RESET);
    } else {
        printf(":: Checking for system upgrades...\n");
    }

    axon_pkg_list_t *installed = axon_pkg_list_new();
    if (!installed) {
        free(filters);
        return 1;
    }

    if (axon_db_list_installed(&local_cfg, installed) != 0 || installed->count == 0) {
        if (filter_count > 0) {
            for (size_t f = 0; f < filter_count; f++) {
                fprintf(stderr, "error: package '%s' is not installed\n", filters[f]);
            }
            axon_pkg_list_free(installed);
            free(filters);
            return 1;
        }
        printf("No installed packages found to upgrade.\n");
        axon_pkg_list_free(installed);
        free(filters);
        return 0;
    }

    if (filter_count > 0) {
        bool missing_filter = false;
        for (size_t f = 0; f < filter_count; f++) {
            bool found = false;
            for (size_t i = 0; i < installed->count; i++) {
                if (installed->packages[i]->name && strcmp(installed->packages[i]->name, filters[f]) == 0) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (cfg->color) {
                    fprintf(stderr, "%serror:%s package '%s%s%s' is not installed\n",
                            ANSI_BOLD_RED, ANSI_RESET, ANSI_BOLD_WHITE, filters[f], ANSI_RESET);
                } else {
                    fprintf(stderr, "error: package '%s' is not installed\n", filters[f]);
                }
                missing_filter = true;
            }
        }
        if (missing_filter) {
            axon_pkg_list_free(installed);
            free(filters);
            return 1;
        }
    }

    axon_repo_mgr_t mgr;
    if (axon_repo_mgr_init(&mgr, &local_cfg) != 0) {
        axon_pkg_list_free(installed);
        free(filters);
        return 1;
    }

    axon_pkg_list_t *to_upgrade = axon_pkg_list_new();
    char **old_versions = calloc(installed->count, sizeof(char *));
    if (!to_upgrade || !old_versions) {
        free(old_versions);
        axon_pkg_list_free(to_upgrade);
        axon_repo_mgr_free(&mgr);
        axon_pkg_list_free(installed);
        free(filters);
        return 1;
    }

    size_t lookup_count = filter_count ? filter_count : installed->count;
    axon_repo_index_t *repo_index = lookup_count > 1 ? axon_repo_index_new(&mgr) : NULL;
    bool is_live_root = (!local_cfg.root_dir || strcmp(local_cfg.root_dir, "/") == 0);

    for (size_t i = 0; i < installed->count; i++) {
        axon_package_t *local_pkg = installed->packages[i];
        if (!local_pkg->name) continue;

        if (filter_count > 0) {
            bool selected = false;
            for (size_t f = 0; f < filter_count; f++) {
                if (strcmp(local_pkg->name, filters[f]) == 0) {
                    selected = true;
                    break;
                }
            }
            if (!selected) continue;
        }

        /* Skip duplicates if already queued */
        bool already_queued = false;
        for (size_t q = 0; q < to_upgrade->count; q++) {
            if (to_upgrade->packages[q]->name && strcmp(to_upgrade->packages[q]->name, local_pkg->name) == 0) {
                already_queued = true;
                break;
            }
        }
        if (already_queued) continue;

        axon_package_t *direct = repo_index ? NULL : axon_repo_find(&mgr, local_pkg->name);
        const axon_package_t *remote = repo_index ? axon_repo_index_find(repo_index, local_pkg->name) : direct;

        if (remote && axon_version_cmp(remote->version, local_pkg->version) > 0) {
            if (is_live_root && axon_is_protected_pkg(local_pkg->name)) {
                if (cfg->color) {
                    fprintf(stderr, "%swarning:%s skipping protected system package '%s%s%s' on live root\n",
                            ANSI_BOLD_YELLOW, ANSI_RESET, ANSI_BOLD_WHITE, local_pkg->name, ANSI_RESET);
                } else {
                    fprintf(stderr, "warning: skipping protected system package '%s' on live root\n",
                            local_pkg->name);
                }
                axon_package_free(direct);
                continue;
            }

            axon_package_t *remote_pkg = repo_index ? axon_package_clone(remote) : direct;
            direct = NULL;
            size_t idx = to_upgrade->count;
            if (axon_pkg_list_add(to_upgrade, remote_pkg) == 0) {
                old_versions[idx] = strdup(local_pkg->version ? local_pkg->version : "unknown");
            } else {
                axon_package_free(remote_pkg);
            }
        }
        axon_package_free(direct);
    }
    axon_repo_index_free(repo_index);

    if (to_upgrade->count == 0) {
        if (cfg->color) {
            printf("%s==>%s %sAll packages are up to date.%s\n",
                   ANSI_BOLD_GREEN, ANSI_RESET, ANSI_BOLD, ANSI_RESET);
        } else {
            printf("==> All packages are up to date.\n");
        }
        for (size_t i = 0; i < installed->count; i++) free(old_versions[i]);
        free(old_versions);
        axon_pkg_list_free(to_upgrade);
        axon_repo_mgr_free(&mgr);
        axon_pkg_list_free(installed);
        free(filters);
        return 0;
    }

    for (size_t i = 0; i < to_upgrade->count; i++) {
        axon_package_t *p = to_upgrade->packages[i];
        const char *old_ver = old_versions[i] ? old_versions[i] : "unknown";
        if (cfg->color) {
            printf("  %s%-25s%s %s%s%s -> %s%s%s [%s%s%s]\n",
                   ANSI_BOLD_WHITE, p->name ? p->name : "unknown", ANSI_RESET,
                   ANSI_RED, old_ver, ANSI_RESET,
                   ANSI_BOLD_GREEN, p->version ? p->version : "", ANSI_RESET,
                   ANSI_BOLD_MAGENTA, p->repo ? p->repo : "remote", ANSI_RESET);
        } else {
            printf("  %-25s %s -> %s [%s]\n",
                   p->name ? p->name : "unknown",
                   old_ver,
                   p->version ? p->version : "",
                   p->repo ? p->repo : "remote");
        }
    }

    size_t total_dl_size = 0;
    size_t total_inst_size = 0;
    for (size_t i = 0; i < to_upgrade->count; i++) {
        axon_package_t *p = to_upgrade->packages[i];
        if (p->csize > 0) total_dl_size += p->csize;
        if (p->isize > 0) total_inst_size += p->isize;
    }

    char dl_str[32], inst_str[32];
    axon_format_size(total_dl_size, dl_str, sizeof(dl_str));
    axon_format_size(total_inst_size, inst_str, sizeof(inst_str));

    if (cfg->color) {
        printf("\n%s==>%s Total packages to upgrade: %s%zu%s\n",
               ANSI_BOLD_GREEN, ANSI_RESET, ANSI_BOLD_YELLOW, to_upgrade->count, ANSI_RESET);
        printf("%sTotal Download Size:%s    %10s\n", ANSI_BOLD, ANSI_RESET, dl_str);
        printf("%sTotal Installed Size:%s   %10s\n\n", ANSI_BOLD, ANSI_RESET, inst_str);
    } else {
        printf("\n==> Total packages to upgrade: %zu\n", to_upgrade->count);
        printf("Total Download Size:    %10s\n", dl_str);
        printf("Total Installed Size:   %10s\n\n", inst_str);
    }

    if (check_only) {
        for (size_t i = 0; i < installed->count; i++) free(old_versions[i]);
        free(old_versions);
        axon_pkg_list_free(to_upgrade);
        axon_repo_mgr_free(&mgr);
        axon_pkg_list_free(installed);
        free(filters);
        return 0;
    }

    if (!noconfirm) {
        if (cfg->color) {
            printf("%s::%s %sProceed with upgrade?%s %s[Y/n]%s ",
                   ANSI_BOLD_BLUE, ANSI_RESET, ANSI_BOLD, ANSI_RESET, ANSI_DIM, ANSI_RESET);
        } else {
            printf(":: Proceed with upgrade? [Y/n] ");
        }
        fflush(stdout);

        char response[64];
        if (fgets(response, sizeof(response), stdin) == NULL) {
            printf("\n");
            for (size_t i = 0; i < installed->count; i++) free(old_versions[i]);
            free(old_versions);
            axon_pkg_list_free(to_upgrade);
            axon_repo_mgr_free(&mgr);
            axon_pkg_list_free(installed);
            free(filters);
            return 1;
        }

        char *r = response;
        while (*r == ' ' || *r == '\t') r++;
        size_t rlen = strlen(r);
        while (rlen > 0 && (r[rlen - 1] == '\n' || r[rlen - 1] == '\r' || r[rlen - 1] == ' ' || r[rlen - 1] == '\t')) {
            r[--rlen] = '\0';
        }

        if (rlen > 0 && r[0] != 'y' && r[0] != 'Y') {
            if (cfg->color) {
                printf("%s::%s %sUpgrade cancelled by user.%s\n",
                       ANSI_BOLD_YELLOW, ANSI_RESET, ANSI_BOLD, ANSI_RESET);
            } else {
                printf(":: Upgrade cancelled by user.\n");
            }
            for (size_t i = 0; i < installed->count; i++) free(old_versions[i]);
            free(old_versions);
            axon_pkg_list_free(to_upgrade);
            axon_repo_mgr_free(&mgr);
            axon_pkg_list_free(installed);
            free(filters);
            return 0;
        }
        printf("\n");
    }

    int overall_status = 0;
    char *hook_manifest = NULL;
    const char *cache_dir = local_cfg.cache_path ? local_cfg.cache_path : "/var/cache/axon/pkg";
    char **downloaded_paths = calloc(to_upgrade->count, sizeof(char *));
    if (!downloaded_paths) {
        overall_status = 1;
        goto cleanup_lists;
    }

    /* Phase 1: Download all packages */
    if (axon_repo_download_pkgs(&mgr, to_upgrade->packages, to_upgrade->count, cache_dir, downloaded_paths) != 0) {
        overall_status = 1;
        goto finish_transaction;
    }

    /* Phase 1b: Verify SHA-256 checksums before conflict checks or extraction */
    for (size_t i = 0; i < to_upgrade->count; i++) {
        axon_package_t *pkg = to_upgrade->packages[i];
        if (!pkg || !pkg->sha256sum || !*pkg->sha256sum || !downloaded_paths[i]) continue;
        if (axon_verify_checksum(downloaded_paths[i], pkg->sha256sum) != 0) {
            if (cfg->color) {
                fprintf(stderr, "%serror:%s SHA-256 checksum mismatch for %s%s%s (%s)\n",
                        ANSI_BOLD_RED, ANSI_RESET, ANSI_BOLD_WHITE,
                        pkg->name ? pkg->name : "package", ANSI_RESET, downloaded_paths[i]);
            } else {
                fprintf(stderr, "error: SHA-256 checksum mismatch for %s (%s)\n",
                        pkg->name ? pkg->name : "package", downloaded_paths[i]);
            }
            unlink(downloaded_paths[i]);
            overall_status = 1;
            goto finish_transaction;
        }
    }

    /* Phase 2: Pre-Commit Conflict Checking */
    if (overwrite) {
        if (cfg->color) {
            printf("%s::%s Overwrite mode enabled, skipping conflict checks for non-critical files...\n",
                   ANSI_BOLD_YELLOW, ANSI_RESET);
        } else {
            printf(":: Overwrite mode enabled, skipping conflict checks for non-critical files...\n");
        }
    } else {
        if (cfg->color) {
            printf("%s::%s Checking for file conflicts...\n", ANSI_BOLD_BLUE, ANSI_RESET);
        } else {
            printf(":: Checking for file conflicts...\n");
        }

        FILE *manifest = no_hooks ? NULL : axon_hook_manifest_open(&hook_manifest);
        if (!no_hooks && !manifest) {
            overall_status = 1;
            goto finish_transaction;
        }
        axon_ownership_index_t ownership = {0};
        bool has_conflicts = false;
        for (size_t i = 0; i < to_upgrade->count; i++) {
            axon_package_t *pkg = to_upgrade->packages[i];
            if (!downloaded_paths[i]) {
                if (manifest) has_conflicts = true;
                continue;
            }
            if (manifest && axon_hook_manifest_package(manifest, &local_cfg, pkg) != 0) {
                has_conflicts = true;
                break;
            }

            char **conflicts = NULL;
            size_t conflict_count = 0;
            if (axon_archive_check_conflicts_indexed(downloaded_paths[i], local_cfg.root_dir,
                                                    pkg->name, &local_cfg, &ownership, manifest,
                                                    &conflicts, &conflict_count) != 0)
                has_conflicts = true;
            if (conflict_count > 0) {
                has_conflicts = true;
                if (cfg->color) {
                    fprintf(stderr, "%serror:%s failed to commit transaction (%s%s%s: conflicting files)\n",
                            ANSI_BOLD_RED, ANSI_RESET, ANSI_BOLD_WHITE, pkg->name, ANSI_RESET);
                    for (size_t c = 0; c < conflict_count; c++) {
                        fprintf(stderr, "   %s%s%s\n", ANSI_BOLD_WHITE, conflicts[c], ANSI_RESET);
                        free(conflicts[c]);
                    }
                } else {
                    fprintf(stderr, "error: failed to commit transaction (%s: conflicting files)\n", pkg->name);
                    for (size_t c = 0; c < conflict_count; c++) {
                        fprintf(stderr, "   %s\n", conflicts[c]);
                        free(conflicts[c]);
                    }
                }
                free(conflicts);
            }
        }

        axon_ownership_index_free(&ownership);
        if (manifest && fclose(manifest) != 0) has_conflicts = true;
        if (has_conflicts) {
            if (cfg->color) {
                fprintf(stderr, "%serror:%s aborting transaction: no files were written to disk\n", ANSI_BOLD_RED, ANSI_RESET);
                fprintf(stderr, "%snote:%s use '%s--overwrite%s' to allow overwriting conflicting files\n",
                        ANSI_BOLD_CYAN, ANSI_RESET, ANSI_BOLD_WHITE, ANSI_RESET);
            } else {
                fprintf(stderr, "error: aborting transaction: no files were written to disk\n");
                fprintf(stderr, "note: use '--overwrite' to allow overwriting conflicting files\n");
            }
            overall_status = 1;
            goto finish_transaction;
        }
    }

    if (!no_hooks && axon_hooks(&local_cfg, to_upgrade, downloaded_paths, "PreTransaction", &hook_manifest) != 0) {
        overall_status = 1;
        goto finish_transaction;
    }

    /* Phase 3: Extract, install, and update local database */
    axon_set_mime_updated(false);
    bool mime_touched = false;

    for (size_t i = 0; i < to_upgrade->count; i++) {
        axon_package_t *pkg = to_upgrade->packages[i];
        char *archive_path = downloaded_paths[i];
        if (!pkg || !pkg->name || !archive_path) continue;

        if (cfg->color) {
            printf("%s::%s Upgrading %s%s%s (%s -> %s) in %s%s%s...\n",
                   ANSI_BOLD_BLUE, ANSI_RESET,
                   ANSI_BOLD_WHITE, pkg->name, ANSI_RESET,
                   old_versions[i] ? old_versions[i] : "unknown",
                   pkg->version ? pkg->version : "",
                   ANSI_BOLD_WHITE, local_cfg.root_dir, ANSI_RESET);
        } else {
            printf(":: Upgrading %s (%s -> %s) in %s...\n",
                   pkg->name,
                   old_versions[i] ? old_versions[i] : "unknown",
                   pkg->version ? pkg->version : "",
                   local_cfg.root_dir);
        }

        if (!no_scriptlets && axon_scriptlet(&local_cfg, archive_path, pkg, "pre_upgrade") != 0) {
            overall_status = 1;
            goto finish_transaction;
        }

        char **installed_files = NULL;
        size_t file_count = 0;
        int erc = axon_archive_extract_pkg(archive_path, local_cfg.root_dir, &installed_files, &file_count);
        if (erc != 0) {
            if (cfg->color) {
                fprintf(stderr, "%serror:%s failed to extract package archive '%s'\n",
                        ANSI_BOLD_RED, ANSI_RESET, archive_path);
            } else {
                fprintf(stderr, "error: failed to extract package archive '%s'\n", archive_path);
            }
            if (!keep_cache) {
                unlink(archive_path);
            }
            for (size_t f = 0; f < file_count; f++) free(installed_files[f]);
            free(installed_files);
            overall_status = 1;
            goto finish_transaction;
        }

        for (size_t f = 0; f < file_count; f++) {
            if (installed_files[f] && axon_path_is_mime(installed_files[f])) {
                mime_touched = true;
            }
        }

        int record_rc = axon_db_record_install(&local_cfg, pkg, (const char **)installed_files, file_count);

        for (size_t f = 0; f < file_count; f++) {
            free(installed_files[f]);
        }
        free(installed_files);

        if (record_rc != 0 || (!no_scriptlets && axon_scriptlet(&local_cfg, archive_path, pkg, "post_upgrade") != 0)) {
            fprintf(stderr, "error: incomplete upgrade of %s; files may already be present\n", pkg->name);
            overall_status = 1;
            goto finish_transaction;
        }

        if (cfg->color) {
            printf("%s==>%s %sSuccessfully upgraded %s%s%s to %s%s%s\n",
                   ANSI_BOLD_GREEN, ANSI_RESET, ANSI_BOLD,
                   ANSI_BOLD_WHITE, pkg->name, ANSI_RESET,
                   ANSI_BOLD_GREEN, pkg->version ? pkg->version : "", ANSI_RESET);
        } else {
            printf("==> Successfully upgraded %s to %s\n", pkg->name, pkg->version ? pkg->version : "");
        }
    }

    if (!no_hooks && axon_hooks(&local_cfg, to_upgrade, downloaded_paths, "PostTransaction", &hook_manifest) != 0) {
        overall_status = 1;
    }

    if (overall_status == 0 && mime_touched) {
        axon_update_mime_database(&local_cfg);
    }

finish_transaction:
    if (hook_manifest) {
        unlink(hook_manifest);
        free(hook_manifest);
    }

    for (size_t i = 0; i < to_upgrade->count; i++) {
        if (!keep_cache && downloaded_paths[i]) unlink(downloaded_paths[i]);
        free(downloaded_paths[i]);
    }
    free(downloaded_paths);

cleanup_lists:
    for (size_t i = 0; i < installed->count; i++) free(old_versions[i]);
    free(old_versions);
    axon_pkg_list_free(to_upgrade);
    axon_repo_mgr_free(&mgr);
    axon_pkg_list_free(installed);
    free(filters);
    return overall_status;
}
