#include "cli.h"
#include "axon/repository.h"
#include "axon/dependency.h"
#include "axon/transaction.h"
#include "axon/database.h"
#include "axon/lifecycle.h"
#include "axon/color.h"
#include "runtime/runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int cmd_get(int argc, char **argv, const axon_config_t *cfg) {
    axon_config_t local_cfg = *cfg;
    bool keep_cache = false;
    const char *assumed[1024];
    size_t target_count = 0;
    local_cfg.assume_installed = assumed;
    local_cfg.assume_installed_count = 0;

    bool no_scriptlets = false, no_hooks = false;
    bool overwrite = false;
    bool noconfirm = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("    --no-scriptlets            skip package install scripts (empty-root bootstrap)\n"
                   "    --no-hooks                 skip transaction hooks\n");
            printf("    --needed                  skip installed packages (also the default)\n"
                   "    --assume-installed <name>  satisfy a bare dependency without installing it; repeatable\n");
            if (cfg->color) {
                printf("%susage:%s  %saxon get%s [%soptions%s] %s<package...>%s\n\n",
                       ANSI_BOLD, ANSI_RESET, ANSI_BOLD_CYAN, ANSI_RESET, ANSI_YELLOW, ANSI_RESET, ANSI_BOLD_WHITE, ANSI_RESET);
                printf("%soptions:%s\n", ANSI_BOLD_BLUE, ANSI_RESET);
                printf("    %s-y, --noconfirm%s     do not prompt for confirmation\n", ANSI_BOLD_CYAN, ANSI_RESET);
                printf("    %s--overwrite%s         overwrite conflicting non-critical files\n", ANSI_BOLD_CYAN, ANSI_RESET);
                printf("    %s--keep-cache%s        keep downloaded package archive in cache\n", ANSI_BOLD_CYAN, ANSI_RESET);
                printf("    %s--cache-dir <path>%s  specify package cache directory\n", ANSI_BOLD_CYAN, ANSI_RESET);
                printf("    %s--parallel <num>%s    set maximum concurrent downloads (default: 5)\n", ANSI_BOLD_CYAN, ANSI_RESET);
                printf("    %s--root <path>%s       specify alternate installation root\n", ANSI_BOLD_CYAN, ANSI_RESET);
                printf("    %s-v, --verbose%s       display verbose download output\n", ANSI_BOLD_CYAN, ANSI_RESET);
                printf("    %s-h, --help%s          display this help message\n", ANSI_BOLD_CYAN, ANSI_RESET);
            } else {
                printf("usage:  axon get [options] <package...>\n\n");
                printf("options:\n");
                printf("    -y, --noconfirm     do not prompt for confirmation\n");
                printf("    --overwrite         overwrite conflicting non-critical files\n");
                printf("    --keep-cache        keep downloaded package archive in cache\n");
                printf("    --cache-dir <path>  specify package cache directory\n");
                printf("    --parallel <num>    set maximum concurrent downloads (default: 5)\n");
                printf("    --root <path>       specify alternate installation root\n");
                printf("    -v, --verbose      display verbose download output\n");
                printf("    -h, --help         display this help message\n");
            }
            return 0;
        } else if (strcmp(argv[i], "-y") == 0 || strcmp(argv[i], "--noconfirm") == 0) {
            noconfirm = true;
        } else if (strcmp(argv[i], "--no-scriptlets") == 0) {
            no_scriptlets = true;
        } else if (strcmp(argv[i], "--no-hooks") == 0) {
            no_hooks = true;
        } else if (strcmp(argv[i], "--needed") == 0) {
            /* Installed packages are already skipped by the resolver. */
        } else if (strcmp(argv[i], "--assume-installed") == 0) {
            if (i + 1 >= argc || !*argv[i + 1] ||
                strspn(argv[i + 1], "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789@._+-") != strlen(argv[i + 1]) ||
                argv[i + 1][0] == '-' || local_cfg.assume_installed_count == 1024) {
                fprintf(stderr, "error: --assume-installed requires a bare package name (no version constraint)\n");
                return 1;
            }
            assumed[local_cfg.assume_installed_count++] = argv[++i];
        } else if (strcmp(argv[i], "--overwrite") == 0) {
            overwrite = true;
        } else if (strcmp(argv[i], "--keep-cache") == 0) {
            keep_cache = true;
        } else if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
            local_cfg.cache_path = argv[++i];
        } else if ((strcmp(argv[i], "--parallel") == 0 || strcmp(argv[i], "-j") == 0) && i + 1 < argc) {
            int p = atoi(argv[++i]);
            local_cfg.parallel_downloads = (p > 0) ? p : 1;
        } else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            local_cfg.root_dir = argv[++i];
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            local_cfg.verbose = true;
        } else if (strcmp(argv[i], "--color") == 0 || strcmp(argv[i], "--color=always") == 0 ||
                   strcmp(argv[i], "--no-color") == 0 || strcmp(argv[i], "--color=never") == 0) {
            /* main already applied these display options. */
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "error: unknown or incomplete get option: %s\n", argv[i]);
            return 1;
        } else {
            target_count++;
        }
    }

    if (target_count == 0) {
        if (cfg->color) {
            fprintf(stderr, "%serror:%s %sno targets specified (use -h for help)%s\n",
                    ANSI_BOLD_RED, ANSI_RESET, ANSI_BOLD, ANSI_RESET);
        } else {
            fprintf(stderr, "error: no targets specified (use -h for help)\n");
        }
        return 1;
    }

    axon_repo_mgr_t mgr;
    if (axon_repo_mgr_init(&mgr, &local_cfg) != 0) {
        if (cfg->color) {
            fprintf(stderr, "%serror:%s failed to initialize repository manager\n", ANSI_BOLD_RED, ANSI_RESET);
        } else {
            fprintf(stderr, "error: failed to initialize repository manager\n");
        }
        return 1;
    }

    axon_pkg_list_t *to_install = axon_pkg_list_new();
    if (!to_install) {
        axon_repo_mgr_free(&mgr);
        return 1;
    }

    int overall_status = 0;
    axon_resolver_t resolver = {.mgr = &mgr};

    for (int i = 1; i < argc; i++) {
        const char *pkgname = argv[i];
        if (pkgname[0] == '-') {
            if ((strcmp(pkgname, "--cache-dir") == 0 || strcmp(pkgname, "--root") == 0 ||
                 strcmp(pkgname, "--assume-installed") == 0 || strcmp(pkgname, "--parallel") == 0 ||
                 strcmp(pkgname, "-j") == 0) && i + 1 < argc) {
                i++;
            }
            continue;
        }

        /* Prevent modifying critical system packages on the host root filesystem */
        if (axon_is_protected_pkg(pkgname) && (!local_cfg.root_dir || strcmp(local_cfg.root_dir, "/") == 0)) {
            if (cfg->color) {
                fprintf(stderr, "%serror:%s package '%s%s%s' is a protected system package and cannot be modified on the host root filesystem\n",
                        ANSI_BOLD_RED, ANSI_RESET, ANSI_BOLD_WHITE, pkgname, ANSI_RESET);
            } else {
                fprintf(stderr, "error: package '%s' is a protected system package and cannot be modified on the host root filesystem\n", pkgname);
            }
            overall_status = 1;
            continue;
        }

        if (axon_resolver_installed(&resolver, pkgname)) {
            if (cfg->color) {
                printf("%swarning:%s package '%s%s%s' is already installed\n",
                       ANSI_BOLD_YELLOW, ANSI_RESET, ANSI_BOLD_WHITE, pkgname, ANSI_RESET);
            } else {
                printf("warning: package '%s' is already installed\n", pkgname);
            }
            continue;
        }

        if (cfg->color) {
            printf("%s::%s Resolving dependencies for %s%s%s...\n",
                   ANSI_BOLD_BLUE, ANSI_RESET, ANSI_BOLD_WHITE, pkgname, ANSI_RESET);
        } else {
            printf(":: Resolving dependencies for %s...\n", pkgname);
        }

        int rrc = axon_resolver_resolve(&resolver, pkgname, to_install);
        if (rrc != 0) {
            if (cfg->color) {
                fprintf(stderr, "%serror:%s failed to resolve dependencies for package '%s%s%s'\n",
                        ANSI_BOLD_RED, ANSI_RESET, ANSI_BOLD_WHITE, pkgname, ANSI_RESET);
            } else {
                fprintf(stderr, "error: failed to resolve dependencies for package '%s'\n", pkgname);
            }
            overall_status = 1;
        }
    }

    axon_resolver_free(&resolver);

    if (overall_status != 0) {
        fprintf(stderr, "error: dependency resolution failed; installation aborted before downloading\n");
        axon_pkg_list_free(to_install);
        axon_repo_mgr_free(&mgr);
        return 1;
    }

    if (to_install->count == 0) {
        if (overall_status == 0) {
            printf("there is nothing to do\n");
        }
        axon_pkg_list_free(to_install);
        axon_repo_mgr_free(&mgr);
        return overall_status;
    }

    if (cfg->color) {
        printf("\n%s::%s %sPackages to install (%zu):%s\n",
               ANSI_BOLD_BLUE, ANSI_RESET, ANSI_BOLD, to_install->count, ANSI_RESET);
        for (size_t i = 0; i < to_install->count; i++) {
            axon_package_t *p = to_install->packages[i];
            printf("   %s%s%s %s%s%s [%s%s%s]\n",
                   ANSI_BOLD_WHITE, p->name ? p->name : "unknown", ANSI_RESET,
                   ANSI_BOLD_GREEN, p->version ? p->version : "", ANSI_RESET,
                   ANSI_BOLD_MAGENTA, p->repo ? p->repo : "remote", ANSI_RESET);
        }
        printf("\n");
    } else {
        printf("\n:: Packages to install (%zu):\n", to_install->count);
        for (size_t i = 0; i < to_install->count; i++) {
            axon_package_t *p = to_install->packages[i];
            printf("   %s %s [%s]\n",
                   p->name ? p->name : "unknown",
                   p->version ? p->version : "",
                   p->repo ? p->repo : "remote");
        }
        printf("\n");
    }

    /* Calculate and display download & installation sizes */
    size_t total_dl_size = 0;
    size_t total_inst_size = 0;
    for (size_t i = 0; i < to_install->count; i++) {
        axon_package_t *p = to_install->packages[i];
        if (p->csize > 0) total_dl_size += p->csize;
        if (p->isize > 0) total_inst_size += p->isize;
    }

    char dl_str[32], inst_str[32];
    axon_format_size(total_dl_size, dl_str, sizeof(dl_str));
    axon_format_size(total_inst_size, inst_str, sizeof(inst_str));

    if (cfg->color) {
        printf("%sTotal Download Size:%s    %10s\n", ANSI_BOLD, ANSI_RESET, dl_str);
        printf("%sTotal Installed Size:%s   %10s\n\n", ANSI_BOLD, ANSI_RESET, inst_str);
    } else {
        printf("Total Download Size:    %10s\n", dl_str);
        printf("Total Installed Size:   %10s\n\n", inst_str);
    }

    /* Interactive confirmation */
    if (!noconfirm) {
        if (cfg->color) {
            printf("%s::%s %sProceed with installation?%s %s[Y/n]%s ",
                   ANSI_BOLD_BLUE, ANSI_RESET, ANSI_BOLD, ANSI_RESET, ANSI_DIM, ANSI_RESET);
        } else {
            printf(":: Proceed with installation? [Y/n] ");
        }
        fflush(stdout);

        char response[64];
        if (fgets(response, sizeof(response), stdin) == NULL) {
            printf("\n");
            axon_pkg_list_free(to_install);
            axon_repo_mgr_free(&mgr);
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
                printf("%s::%s %sInstallation cancelled by user.%s\n",
                       ANSI_BOLD_YELLOW, ANSI_RESET, ANSI_BOLD, ANSI_RESET);
            } else {
                printf(":: Installation cancelled by user.\n");
            }
            axon_pkg_list_free(to_install);
            axon_repo_mgr_free(&mgr);
            return 0;
        }
        printf("\n");
    }

    const char *cache_dir = local_cfg.cache_path ? local_cfg.cache_path : "/var/cache/axon/pkg";
    char **downloaded_paths = calloc(to_install->count, sizeof(char *));
    if (!downloaded_paths) {
        axon_pkg_list_free(to_install);
        axon_repo_mgr_free(&mgr);
        return 1;
    }

    /* Phase 1: Download all packages */
    if (axon_repo_download_pkgs(&mgr, to_install->packages, to_install->count, cache_dir, downloaded_paths) != 0) {
        if (!keep_cache) {
            for (size_t i = 0; i < to_install->count; i++) {
                if (downloaded_paths[i]) unlink(downloaded_paths[i]);
            }
        }
        for (size_t i = 0; i < to_install->count; i++) free(downloaded_paths[i]);
        free(downloaded_paths);
        axon_pkg_list_free(to_install);
        axon_repo_mgr_free(&mgr);
        return 1;
    }

    /* Phase 1b: Verify SHA-256 checksums before conflict checks or extraction */
    for (size_t i = 0; i < to_install->count; i++) {
        axon_package_t *pkg = to_install->packages[i];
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
            if (!keep_cache) {
                for (size_t j = 0; j < to_install->count; j++) {
                    if (downloaded_paths[j]) unlink(downloaded_paths[j]);
                }
            }
            for (size_t j = 0; j < to_install->count; j++) free(downloaded_paths[j]);
            free(downloaded_paths);
            axon_pkg_list_free(to_install);
            axon_repo_mgr_free(&mgr);
            return 1;
        }
    }

    char *hook_manifest = NULL;

    /* Phase 2: Pre-Commit Conflict Checking across all downloaded packages */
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
        for (size_t i = 0; i < to_install->count; i++) {
            axon_package_t *pkg = to_install->packages[i];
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

    if (!no_hooks && axon_hooks(&local_cfg, to_install, downloaded_paths, "PreTransaction", &hook_manifest) != 0) {
        overall_status = 1;
        goto finish_transaction;
    }

    /* Phase 3: Extract, install, and record in local database */
    axon_set_mime_updated(false);
    bool mime_touched = false;

    for (size_t i = 0; i < to_install->count; i++) {
        axon_package_t *pkg = to_install->packages[i];
        char *archive_path = downloaded_paths[i];
        if (!pkg || !pkg->name || !archive_path) continue;

        if (cfg->color) {
            printf("%s::%s Extracting %s%s%s to %s%s%s...\n",
                   ANSI_BOLD_BLUE, ANSI_RESET,
                   ANSI_BOLD_WHITE, pkg->name, ANSI_RESET,
                   ANSI_BOLD_WHITE, local_cfg.root_dir, ANSI_RESET);
        } else {
            printf(":: Extracting %s to %s...\n", pkg->name, local_cfg.root_dir);
        }

        if (!no_scriptlets && axon_scriptlet(&local_cfg, archive_path, pkg, "pre_install") != 0) {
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

        /* Never report success if package metadata could not be recorded. */
        int record_rc = axon_db_record_install(&local_cfg, pkg, (const char **)installed_files, file_count);

        for (size_t f = 0; f < file_count; f++) {
            free(installed_files[f]);
        }
        free(installed_files);

        if (record_rc != 0 || (!no_scriptlets && axon_scriptlet(&local_cfg, archive_path, pkg, "post_install") != 0)) {
            fprintf(stderr, "error: incomplete installation of %s; files may already be present\n", pkg->name);
            overall_status = 1;
            goto finish_transaction;
        }

        if (cfg->color) {
            printf("%s==>%s %sSuccessfully installed %s%s%s %s%s%s\n",
                   ANSI_BOLD_GREEN, ANSI_RESET, ANSI_BOLD,
                   ANSI_BOLD_WHITE, pkg->name, ANSI_RESET,
                   ANSI_BOLD_GREEN, pkg->version ? pkg->version : "", ANSI_RESET);
        } else {
            printf("==> Successfully installed %s %s\n", pkg->name, pkg->version ? pkg->version : "");
        }
    }

    if (!no_hooks && axon_hooks(&local_cfg, to_install, downloaded_paths, "PostTransaction", &hook_manifest) != 0)
        overall_status = 1;

    if (overall_status == 0 && mime_touched) {
        axon_update_mime_database(&local_cfg);
    }

finish_transaction:
    if (hook_manifest) { unlink(hook_manifest); free(hook_manifest); }
    for (size_t i = 0; i < to_install->count; i++) {
        if (!keep_cache && downloaded_paths[i]) unlink(downloaded_paths[i]);
        free(downloaded_paths[i]);
    }
    free(downloaded_paths);
    axon_pkg_list_free(to_install);
    axon_repo_mgr_free(&mgr);
    return overall_status;
}
