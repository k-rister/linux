#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only

import unittest

from ac701_endpoint_core_model import AC701EndpointCore


class AC701EndpointCoreModelTests(unittest.TestCase):
    def test_reset_values(self):
        core = AC701EndpointCore()
        self.assertEqual(core.read(0x000), 0x41433731)
        self.assertEqual(core.read(0x004), 0x00010000)
        self.assertEqual(core.read(0x00C), 1)
        self.assertEqual(core.read(0x028), 0)
        self.assertFalse(core.busy)
        self.assertFalse(core.done)
        self.assertFalse(core.error)
        self.assertFalse(core.irq)

    def test_mailbox_command_completes_and_increments_sequence(self):
        core = AC701EndpointCore()
        core.write(0x020, 0x12345678)
        core.write(0x008, 1)
        self.assertTrue(core.busy)
        self.assertFalse(core.done)
        core.tick()
        self.assertEqual(core.read(0x024), 0x12345678)
        self.assertEqual(core.read(0x028), 1)
        self.assertFalse(core.busy)
        self.assertTrue(core.done)
        self.assertFalse(core.error)

    def test_dma_command_waits_then_completes(self):
        core = AC701EndpointCore()
        core.write(0x030, 0x11111111)
        core.write(0x034, 0x22222222)
        core.write(0x038, 0x33333333)
        core.write(0x03C, 0x44444444)
        core.write(0x040, 4096)
        core.write(0x044, 0xA5A5A5A5)
        core.write(0x008, 2)
        self.assertTrue(core.busy)
        core.tick()
        self.assertTrue(core.dma_req)
        core.complete_dma()
        core.tick()
        self.assertFalse(core.busy)
        self.assertTrue(core.done)
        self.assertFalse(core.error)
        self.assertEqual(core.read(0x048), (1 << 16) | 3)

    def test_dma_timeout_reports_error(self):
        core = AC701EndpointCore(timeout_cycles=3)
        core.write(0x008, 2)
        core.tick()
        core.tick()
        core.tick()
        core.tick()
        self.assertFalse(core.busy)
        self.assertTrue(core.done)
        self.assertTrue(core.error)
        self.assertEqual(core.read(0x048), 4)

    def test_unsupported_command_fails_immediately(self):
        core = AC701EndpointCore()
        core.write(0x008, 0x10)
        self.assertFalse(core.busy)
        self.assertTrue(core.done)
        self.assertTrue(core.error)

    def test_reset_command_clears_runtime_state(self):
        core = AC701EndpointCore()
        core.write(0x020, 0xDEADBEEF)
        core.write(0x010, 1)
        core.write(0x008, 3)
        self.assertTrue(core.busy)
        core.tick()
        self.assertEqual(core.read(0x01C), 2)
        self.assertEqual(core.read(0x020), 0)
        self.assertEqual(core.read(0x010), 0)
        self.assertEqual(core.read(0x028), 1)
        self.assertFalse(core.busy)
        self.assertTrue(core.done)
        self.assertFalse(core.error)

    def test_interrupt_enable_gates_irq(self):
        core = AC701EndpointCore()
        self.assertFalse(core.irq)
        core.write(0x010, 1)
        core.write(0x008, 1)
        core.tick()
        self.assertTrue(core.irq)


if __name__ == "__main__":
    unittest.main()
