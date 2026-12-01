#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later

exec timeout 180 build/debug/tests/Gui_tests_run --gtest_filter=CloseAllDocumentsTest.*
