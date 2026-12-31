# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""CTest fixture setup for the QEMU test cases (SPEC-012).

The individual QEMU tests are separate CTest tests so they can be selected
and rerun on their own and executed in parallel with `ctest -j`. This setup
test runs once before them: it generates the client key, builds all test
images and creates the shared base flash image. The individual tests then run
with QEMU_USE_PREBUILT=1 and only read these artefacts.
"""

from conftest import flash_base, images  # noqa: F401


def test_prepare_images(images, flash_base):  # noqa: ARG001
    """Build the client key, test images and base flash image."""
    assert images["v1"][0].exists()
    assert flash_base.exists()
