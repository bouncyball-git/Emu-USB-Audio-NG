#!/bin/sh
# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# uninstall.sh - remove E-MU USB from this Mac: what install.sh or the
# installer package put there (docs/macos-plan.md, step 6).
#
#   sudo macos/uninstall.sh
#
# The work is packaging/uninstall.sh's - the same script the package installs
# as "/Library/Application Support/emusbk/uninstall.sh" - so the source tree
# and an installed copy remove exactly the same things. The users' settings
# are kept.
here=$(cd "$(dirname "$0")" && pwd)
exec sh "$here/packaging/uninstall.sh" "$@"
