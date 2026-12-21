// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Jahred Love. All rights reserved.

/** @file
 * jlo_tool's project commands, implemented in deps.c and release.c. */

#ifndef JELLO_TOOLS_DEPS_H
#define JELLO_TOOLS_DEPS_H

int jlo_get_deps_main(int argc, char** argv);
int jlo_init_main(int argc, char** argv);
int jlo_install_package_main(int argc, char** argv);
int jlo_release_main(int argc, char** argv);

#endif
