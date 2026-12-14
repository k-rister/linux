// SPDX-License-Identifier: GPL-2.0-only

`default_nettype none

module ac701_endpoint_core #(
    parameter int unsigned TIMEOUT_CYCLES = 100,
    parameter logic [31:0] IDENT_MAGIC_VALUE = 32'h41433731,
    parameter logic [31:0] IDENT_VERSION_VALUE = 32'h00010000
) (
    input  wire         clk,
    input  wire         rst_n,
    input  wire         bus_we,
    input  wire  [11:0] bus_addr,
    input  wire  [31:0] bus_wdata,
    output logic [31:0] bus_rdata,
    output wire         busy,
    output wire         done,
    output wire         error,
    output wire         irq,
    output wire         dma_req,
    output wire  [63:0] dma_read_addr,
    output wire  [63:0] dma_write_addr,
    output wire  [31:0] dma_len,
    output wire  [31:0] dma_pattern,
    input  wire         dma_done,
    input  wire         dma_error
);

    localparam logic [11:0] ADDR_IDENT_MAGIC           = 12'h000;
    localparam logic [11:0] ADDR_IDENT_VERSION         = 12'h004;
    localparam logic [11:0] ADDR_CONTROL               = 12'h008;
    localparam logic [11:0] ADDR_STATUS                = 12'h00c;
    localparam logic [11:0] ADDR_INTERRUPT_ENABLE      = 12'h010;
    localparam logic [11:0] ADDR_INTERRUPT_STATUS      = 12'h014;
    localparam logic [11:0] ADDR_RESET_CONTROL         = 12'h018;
    localparam logic [11:0] ADDR_RESET_STATUS          = 12'h01c;
    localparam logic [11:0] ADDR_MAILBOX_H2D           = 12'h020;
    localparam logic [11:0] ADDR_MAILBOX_D2H           = 12'h024;
    localparam logic [11:0] ADDR_MAILBOX_SEQUENCE      = 12'h028;
    localparam logic [11:0] ADDR_DMA_READ_ADDR_LOW     = 12'h030;
    localparam logic [11:0] ADDR_DMA_READ_ADDR_HIGH    = 12'h034;
    localparam logic [11:0] ADDR_DMA_WRITE_ADDR_LOW    = 12'h038;
    localparam logic [11:0] ADDR_DMA_WRITE_ADDR_HIGH   = 12'h03c;
    localparam logic [11:0] ADDR_DMA_LENGTH            = 12'h040;
    localparam logic [11:0] ADDR_DMA_PATTERN           = 12'h044;
    localparam logic [11:0] ADDR_DMA_STATUS            = 12'h048;

    localparam logic [31:0] CMD_IDLE     = 32'd0;
    localparam logic [31:0] CMD_MAILBOX  = 32'd1;
    localparam logic [31:0] CMD_DMA      = 32'd2;
    localparam logic [31:0] CMD_RESET    = 32'd3;

    typedef enum logic [2:0] {
        STATE_IDLE,
        STATE_MAILBOX,
        STATE_DMA_START,
        STATE_DMA_WAIT,
        STATE_RESET
    } state_t;

    state_t state;
    logic [31:0] control;
    logic [31:0] interrupt_enable;
    logic [31:0] interrupt_status;
    logic [31:0] reset_status;
    logic [31:0] mailbox_h2d;
    logic [31:0] mailbox_d2h;
    logic [7:0] mailbox_sequence;
    logic [63:0] dma_read_address;
    logic [63:0] dma_write_address;
    logic [31:0] dma_length;
    logic [31:0] dma_pattern_value;
    logic [31:0] dma_status;
    logic [31:0] timeout_counter;
    logic busy_q;
    logic done_q;
    logic error_q;
    logic dma_req_q;

    assign busy = busy_q;
    assign done = done_q;
    assign error = error_q;
    assign irq = interrupt_enable[0] & (done_q | error_q);
    assign dma_req = dma_req_q;
    assign dma_read_addr = dma_read_address;
    assign dma_write_addr = dma_write_address;
    assign dma_len = dma_length;
    assign dma_pattern = dma_pattern_value;

    always_comb begin
        case (bus_addr)
            ADDR_IDENT_MAGIC:         bus_rdata = IDENT_MAGIC_VALUE;
            ADDR_IDENT_VERSION:       bus_rdata = IDENT_VERSION_VALUE;
            ADDR_CONTROL:             bus_rdata = control;
            ADDR_STATUS:              bus_rdata = {8'h00, mailbox_sequence, 20'h00000,
                                                   error_q, done_q, busy_q, 1'b1};
            ADDR_INTERRUPT_ENABLE:    bus_rdata = interrupt_enable;
            ADDR_INTERRUPT_STATUS:    bus_rdata = interrupt_status;
            ADDR_RESET_CONTROL:       bus_rdata = 32'h00000000;
            ADDR_RESET_STATUS:        bus_rdata = reset_status;
            ADDR_MAILBOX_H2D:         bus_rdata = mailbox_h2d;
            ADDR_MAILBOX_D2H:         bus_rdata = mailbox_d2h;
            ADDR_MAILBOX_SEQUENCE:    bus_rdata = {24'h000000, mailbox_sequence};
            ADDR_DMA_READ_ADDR_LOW:   bus_rdata = dma_read_address[31:0];
            ADDR_DMA_READ_ADDR_HIGH:  bus_rdata = dma_read_address[63:32];
            ADDR_DMA_WRITE_ADDR_LOW:  bus_rdata = dma_write_address[31:0];
            ADDR_DMA_WRITE_ADDR_HIGH: bus_rdata = dma_write_address[63:32];
            ADDR_DMA_LENGTH:          bus_rdata = dma_length;
            ADDR_DMA_PATTERN:         bus_rdata = dma_pattern_value;
            ADDR_DMA_STATUS:          bus_rdata = dma_status;
            default:                  bus_rdata = 32'h00000000;
        endcase
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state             <= STATE_IDLE;
            control           <= CMD_IDLE;
            interrupt_enable  <= 32'h00000000;
            interrupt_status  <= 32'h00000000;
            reset_status      <= 32'h00000000;
            mailbox_h2d       <= 32'h00000000;
            mailbox_d2h       <= 32'h00000000;
            mailbox_sequence  <= 8'h00;
            dma_read_address  <= 64'h0000000000000000;
            dma_write_address <= 64'h0000000000000000;
            dma_length        <= 32'h00000000;
            dma_pattern_value <= 32'h00000000;
            dma_status        <= 32'h00000000;
            timeout_counter   <= 32'h00000000;
            busy_q            <= 1'b0;
            done_q            <= 1'b0;
            error_q           <= 1'b0;
            dma_req_q         <= 1'b0;
        end else begin
            if (bus_we) begin
                case (bus_addr)
                    ADDR_CONTROL: begin
                        if (state == STATE_IDLE) begin
                            control <= bus_wdata;
                            busy_q  <= 1'b1;
                            done_q  <= 1'b0;
                            error_q <= 1'b0;
                            timeout_counter <= 32'h00000000;
                            case (bus_wdata)
                                CMD_MAILBOX: state <= STATE_MAILBOX;
                                CMD_DMA:     state <= STATE_DMA_START;
                                CMD_RESET:   state <= STATE_RESET;
                                default: begin
                                    busy_q  <= 1'b0;
                                    done_q  <= 1'b1;
                                    error_q <= 1'b1;
                                    state   <= STATE_IDLE;
                                end
                            endcase
                        end
                    end
                    ADDR_INTERRUPT_ENABLE:   interrupt_enable <= bus_wdata;
                    ADDR_INTERRUPT_STATUS:   interrupt_status <= interrupt_status & ~bus_wdata;
                    ADDR_MAILBOX_H2D:        mailbox_h2d <= bus_wdata;
                    ADDR_DMA_READ_ADDR_LOW:  dma_read_address[31:0] <= bus_wdata;
                    ADDR_DMA_READ_ADDR_HIGH: dma_read_address[63:32] <= bus_wdata;
                    ADDR_DMA_WRITE_ADDR_LOW: dma_write_address[31:0] <= bus_wdata;
                    ADDR_DMA_WRITE_ADDR_HIGH: dma_write_address[63:32] <= bus_wdata;
                    ADDR_DMA_LENGTH:         dma_length <= bus_wdata;
                    ADDR_DMA_PATTERN:        dma_pattern_value <= bus_wdata;
                    default: ;
                endcase
            end else begin
                case (state)
                    STATE_IDLE: ;
                    STATE_MAILBOX: begin
                        mailbox_d2h      <= mailbox_h2d;
                        mailbox_sequence <= mailbox_sequence + 8'd1;
                        control          <= CMD_IDLE;
                        busy_q           <= 1'b0;
                        done_q           <= 1'b1;
                        error_q          <= 1'b0;
                        state            <= STATE_IDLE;
                    end
                    STATE_DMA_START: begin
                        dma_req_q <= 1'b1;
                        state     <= STATE_DMA_WAIT;
                    end
                    STATE_DMA_WAIT: begin
                        if (dma_done) begin
                            dma_req_q <= 1'b0;
                            dma_status <= {8'h00, mailbox_sequence + 8'd1, 20'h00000,
                                           dma_error, 1'b1, 1'b1};
                            mailbox_sequence <= mailbox_sequence + 8'd1;
                            control          <= CMD_IDLE;
                            busy_q           <= 1'b0;
                            done_q           <= 1'b1;
                            error_q          <= dma_error;
                            state            <= STATE_IDLE;
                        end else if (dma_error) begin
                            dma_req_q <= 1'b0;
                            dma_status <= {8'h00, mailbox_sequence, 20'h00000,
                                           1'b1, 1'b0, 1'b0};
                            control   <= CMD_IDLE;
                            busy_q    <= 1'b0;
                            done_q    <= 1'b1;
                            error_q   <= 1'b1;
                            state     <= STATE_IDLE;
                        end else begin
                            timeout_counter <= timeout_counter + 32'd1;
                            if (timeout_counter >= TIMEOUT_CYCLES) begin
                                dma_req_q <= 1'b0;
                                dma_status <= {8'h00, mailbox_sequence, 20'h00000,
                                               1'b1, 1'b0, 1'b0};
                                control   <= CMD_IDLE;
                                busy_q    <= 1'b0;
                                done_q    <= 1'b1;
                                error_q   <= 1'b1;
                                state     <= STATE_IDLE;
                            end
                        end
                    end
                    STATE_RESET: begin
                        interrupt_enable  <= 32'h00000000;
                        interrupt_status  <= 32'h00000000;
                        reset_status      <= 32'h00000002;
                        mailbox_h2d       <= 32'h00000000;
                        mailbox_d2h       <= 32'h00000000;
                        dma_read_address  <= 64'h0000000000000000;
                        dma_write_address <= 64'h0000000000000000;
                        dma_length        <= 32'h00000000;
                        dma_pattern_value <= 32'h00000000;
                        dma_status        <= 32'h00000000;
                        timeout_counter   <= 32'h00000000;
                        control           <= CMD_IDLE;
                        mailbox_sequence  <= mailbox_sequence + 8'd1;
                        busy_q            <= 1'b0;
                        done_q            <= 1'b1;
                        error_q           <= 1'b0;
                        dma_req_q         <= 1'b0;
                        state             <= STATE_IDLE;
                    end
                    default: state <= STATE_IDLE;
                endcase
            end
        end
    end

endmodule

`default_nettype wire
