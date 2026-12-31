#!/usr/bin/env python
# -*- coding: utf-8 -*-
import os
import tempfile

import pytest

from ydb.tests.library.harness.kikimr_config import KikimrConfigGenerator
from ydb.tests.library.harness.kikimr_runner import KiKiMR


def test_fileset_directory_is_not_yet_a_cluster_pdisk():
    """
    Functional FileSet coverage needs phase 5: directory paths in the cluster
    harness, YAML validation, and the EnableFileSetPDisk flag. The current
    harness still creates file-backed PDisks, so this test records that gap
    instead of pretending a FileSet cluster can start.
    """
    generator = KikimrConfigGenerator()
    pdisk_paths = [info['pdisk_path'] for info in generator.pdisks_info]
    assert pdisk_paths
    assert all(not os.path.isdir(path) for path in pdisk_paths)

    with tempfile.TemporaryDirectory() as tmp:
        fileset = os.path.join(tmp, 'pdisk1')
        os.mkdir(fileset)
        assert os.path.isdir(fileset)

    pytest.skip('FileSet cluster bootstrap is phase 5; harness still uses file-backed PDisks')


class TestFileSetPDiskCluster(object):
    def test_default_cluster_still_starts_on_file_pdisks(self):
        cluster = KiKiMR()
        cluster.start()
        try:
            assert cluster.nodes
        finally:
            cluster.stop()
