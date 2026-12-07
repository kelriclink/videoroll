"""Offline tests for typed CUDA readiness, without loading real models."""
import unittest
from types import SimpleNamespace
from unittest.mock import MagicMock

import youdub_bridge as bridge


class CUDAReadinessTests(unittest.TestCase):
    def torch(self):
        torch = MagicMock()
        torch.version = SimpleNamespace(cuda="12.4")
        torch.cuda.is_available.return_value = True
        (torch.ones.return_value + 1).item.return_value = 2
        return torch

    def test_actual_compute_and_sync(self):
        torch = self.torch()
        bridge.require_cuda_compute(torch, "cuda:0")
        torch.ones.assert_called_once_with(1, device="cuda:0")
        torch.cuda.synchronize.assert_called_once_with("cuda:0")

    def test_missing_cuda_is_transient(self):
        torch = self.torch()
        torch.cuda.is_available.return_value = False
        with self.assertRaises(bridge.GPUNotReady):
            bridge.require_cuda_compute(torch)
        torch.ones.assert_not_called()

    def test_initialization_error_from_real_compute_is_transient(self):
        torch = self.torch()
        torch.ones.side_effect = RuntimeError("CUDA error: initialization error")
        with self.assertRaises(bridge.GPUNotReady):
            bridge.require_cuda_compute(torch)

    def test_cpu_build_and_oom_are_not_transient(self):
        torch = self.torch()
        torch.version.cuda = None
        with self.assertRaisesRegex(RuntimeError, "CUDA-enabled PyTorch build") as raised:
            bridge.require_cuda_compute(torch)
        self.assertNotIsInstance(raised.exception, bridge.GPUNotReady)
        torch = self.torch()
        torch.ones.side_effect = RuntimeError("CUDA out of memory")
        with self.assertRaisesRegex(RuntimeError, "out of memory") as raised:
            bridge.require_cuda_compute(torch)
        self.assertNotIsInstance(raised.exception, bridge.GPUNotReady)

    def test_legacy_error_classification_is_narrow(self):
        prefix = "DEVICE=cuda is configured, but CUDA is not available in the current PyTorch runtime. "
        self.assertTrue(bridge.cuda_device_error(prefix + "torch.version.cuda=12.4."))
        self.assertFalse(bridge.cuda_device_error(prefix + "torch.version.cuda=None."))
        self.assertFalse(bridge.cuda_device_error("CUDA out of memory"))
        self.assertFalse(bridge.cuda_device_error("invalid device ordinal"))
        self.assertFalse(bridge.cuda_device_error("Model not installed"))
