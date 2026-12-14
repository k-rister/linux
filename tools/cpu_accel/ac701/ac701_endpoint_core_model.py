#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only

"""Golden model for the AC701 endpoint control register core."""

from dataclasses import dataclass, field


CMD_IDLE = 0
CMD_MAILBOX = 1
CMD_DMA = 2
CMD_RESET = 3


@dataclass
class AC701EndpointCore:
    timeout_cycles: int = 100
    state: str = "idle"
    control: int = 0
    interrupt_enable: int = 0
    interrupt_status: int = 0
    reset_status: int = 0
    mailbox_h2d: int = 0
    mailbox_d2h: int = 0
    mailbox_sequence: int = 0
    dma_read_address: int = 0
    dma_write_address: int = 0
    dma_length: int = 0
    dma_pattern: int = 0
    dma_status: int = 0
    timeout_counter: int = 0
    busy: bool = False
    done: bool = False
    error: bool = False
    dma_req: bool = False
    dma_done: bool = False
    dma_error: bool = False
    history: list = field(default_factory=list)

    def write(self, offset: int, value: int) -> None:
        if offset == 0x008:
            if self.state == "idle":
                self.control = value
                self.busy = True
                self.done = False
                self.error = False
                self.timeout_counter = 0
                if value == CMD_MAILBOX:
                    self.state = "mailbox"
                elif value == CMD_DMA:
                    self.state = "dma_start"
                elif value == CMD_RESET:
                    self.state = "reset"
                else:
                    self.busy = False
                    self.done = True
                    self.error = True
                    self.state = "idle"
        elif offset == 0x010:
            self.interrupt_enable = value
        elif offset == 0x014:
            self.interrupt_status &= ~value
        elif offset == 0x020:
            self.mailbox_h2d = value
        elif offset == 0x030:
            self.dma_read_address = (self.dma_read_address & 0xFFFFFFFF00000000) | value
        elif offset == 0x034:
            self.dma_read_address = (self.dma_read_address & 0xFFFFFFFF) | (value << 32)
        elif offset == 0x038:
            self.dma_write_address = (self.dma_write_address & 0xFFFFFFFF00000000) | value
        elif offset == 0x03C:
            self.dma_write_address = (self.dma_write_address & 0xFFFFFFFF) | (value << 32)
        elif offset == 0x040:
            self.dma_length = value
        elif offset == 0x044:
            self.dma_pattern = value
        self.history.append(("write", offset, value))

    def read(self, offset: int) -> int:
        if offset == 0x000:
            return 0x41433731
        if offset == 0x004:
            return 0x00010000
        if offset == 0x008:
            return self.control
        if offset == 0x00C:
            return (
                1
                | (int(self.busy) << 1)
                | (int(self.done) << 2)
                | (int(self.error) << 3)
                | (self.mailbox_sequence << 16)
            )
        if offset == 0x010:
            return self.interrupt_enable
        if offset == 0x014:
            return self.interrupt_status
        if offset == 0x018:
            return 0
        if offset == 0x01C:
            return self.reset_status
        if offset == 0x020:
            return self.mailbox_h2d
        if offset == 0x024:
            return self.mailbox_d2h
        if offset == 0x028:
            return self.mailbox_sequence & 0xFF
        if offset == 0x030:
            return self.dma_read_address & 0xFFFFFFFF
        if offset == 0x034:
            return (self.dma_read_address >> 32) & 0xFFFFFFFF
        if offset == 0x038:
            return self.dma_write_address & 0xFFFFFFFF
        if offset == 0x03C:
            return (self.dma_write_address >> 32) & 0xFFFFFFFF
        if offset == 0x040:
            return self.dma_length
        if offset == 0x044:
            return self.dma_pattern
        if offset == 0x048:
            return self.dma_status
        return 0

    @property
    def irq(self) -> bool:
        return bool(self.interrupt_enable & 1 and (self.done or self.error))

    def tick(self) -> None:
        if self.state == "mailbox":
            self.mailbox_d2h = self.mailbox_h2d
            self.mailbox_sequence = (self.mailbox_sequence + 1) & 0xFF
            self.control = CMD_IDLE
            self.busy = False
            self.done = True
            self.error = False
            self.state = "idle"
        elif self.state == "dma_start":
            self.dma_req = True
            self.state = "dma_wait"
        elif self.state == "dma_wait":
            if self.dma_done:
                self.dma_req = False
                self.dma_status = (
                    3
                    | (int(self.dma_error) << 2)
                    | (((self.mailbox_sequence + 1) & 0xFF) << 16)
                )
                self.mailbox_sequence = (self.mailbox_sequence + 1) & 0xFF
                self.control = CMD_IDLE
                self.busy = False
                self.done = True
                self.error = self.dma_error
                self.state = "idle"
            elif self.dma_error:
                self.dma_req = False
                self.dma_status = 4 | (self.mailbox_sequence << 16)
                self.control = CMD_IDLE
                self.busy = False
                self.done = True
                self.error = True
                self.state = "idle"
            else:
                self.timeout_counter += 1
                if self.timeout_counter >= self.timeout_cycles:
                    self.dma_req = False
                    self.dma_status = 4 | (self.mailbox_sequence << 16)
                    self.control = CMD_IDLE
                    self.busy = False
                    self.done = True
                    self.error = True
                    self.state = "idle"
        elif self.state == "reset":
            self.interrupt_enable = 0
            self.interrupt_status = 0
            self.reset_status = 2
            self.mailbox_h2d = 0
            self.mailbox_d2h = 0
            self.dma_read_address = 0
            self.dma_write_address = 0
            self.dma_length = 0
            self.dma_pattern = 0
            self.dma_status = 0
            self.timeout_counter = 0
            self.control = CMD_IDLE
            self.mailbox_sequence = (self.mailbox_sequence + 1) & 0xFF
            self.busy = False
            self.done = True
            self.error = False
            self.dma_req = False
            self.state = "idle"
        self.history.append(("tick", self.state, self.busy, self.done, self.error))

    def complete_dma(self, error: bool = False) -> None:
        self.dma_done = True
        self.dma_error = error
