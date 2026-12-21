// BUFMR -> BUFR on the Cmod A7-35T (openXC7/nextpnr#15), self-checking.
//
// The 12 MHz clock (L17, a clock-capable pin of bank 14) drives a BUFMR,
// which drives two BUFRs: bufr0 divides by 1, bufr1 by 4. A BUFG on the
// same pin is the reference. Each BUFR clocks a Gray-coded counter; the
// BUFG domain samples both once a second and sends over the UART (J18,
// 115200 8N1):
//     R0=00B71B00 R1=002DC6C0
// i.e. 12000000 and 3000000 cycles per second, in hex, when both paths
// work. A dead regional clock reads 00000000. led[0] (bufr0) and led[1]
// (bufr1) blink at about 1.4 Hz; the RGB red LED (BUFG) flashes once a
// second.
module top (
    input  wire clk,
    output wire [1:0] led,
    output wire led0_r,
    output wire uart_tx
);
    wire clk_ibuf, clk_mr, clk_r0, clk_r1, clk_g;
    IBUF ibuf (.I(clk), .O(clk_ibuf));
    BUFMR bufmr (.I(clk_ibuf), .O(clk_mr));
    BUFR #(.BUFR_DIVIDE("1")) bufr0 (.I(clk_mr), .CE(1'b1), .CLR(1'b0), .O(clk_r0));
    BUFR #(.BUFR_DIVIDE("4")) bufr1 (.I(clk_mr), .CE(1'b1), .CLR(1'b0), .O(clk_r1));
    BUFG bufg (.I(clk_ibuf), .O(clk_g));

    // Regional domains: a binary counter and its Gray code.
    reg [31:0] b0 = 0, g0 = 0, b1 = 0, g1 = 0;
    always @(posedge clk_r0) begin b0 <= b0 + 1; g0 <= (b0 + 1) ^ ((b0 + 1) >> 1); end
    always @(posedge clk_r1) begin b1 <= b1 + 1; g1 <= (b1 + 1) ^ ((b1 + 1) >> 1); end
    assign led[0] = b0[22];
    assign led[1] = b1[20];

    // Reference domain.
    (* ASYNC_REG = "TRUE" *) reg [31:0] s0a = 0, s0b = 0, s1a = 0, s1b = 0;
    always @(posedge clk_g) begin s0a <= g0; s0b <= s0a; s1a <= g1; s1b <= s1a; end

    function [31:0] gray2bin(input [31:0] g);
        integer i;
        begin
            gray2bin[31] = g[31];
            for (i = 30; i >= 0; i = i - 1) gray2bin[i] = gray2bin[i + 1] ^ g[i];
        end
    endfunction

    reg [23:0] tick = 0;
    reg [31:0] p0 = 0, p1 = 0, d0 = 0, d1 = 0;
    reg go = 0;
    always @(posedge clk_g) begin
        go <= 0;
        if (tick == 24'd11_999_999) begin
            tick <= 0;
            d0 <= gray2bin(s0b) - p0; p0 <= gray2bin(s0b);
            d1 <= gray2bin(s1b) - p1; p1 <= gray2bin(s1b);
            go <= 1;
        end else
            tick <= tick + 1;
    end
    assign led0_r = ~tick[23];

    // UART: "R0=xxxxxxxx R1=xxxxxxxx\r\n", 25 characters.
    function [7:0] hex(input [3:0] n);
        hex = (n < 10) ? (8'h30 + n) : (8'h37 + n);
    endfunction
    reg [31:0] m0 = 0, m1 = 0;
    reg [4:0] idx = 0;
    reg busy = 0;
    reg [7:0] ch;
    always @* begin
        case (idx)
            0: ch = "R";  1: ch = "0";  2: ch = "=";
            3: ch = hex(m0[31:28]); 4: ch = hex(m0[27:24]); 5: ch = hex(m0[23:20]); 6: ch = hex(m0[19:16]);
            7: ch = hex(m0[15:12]); 8: ch = hex(m0[11:8]);  9: ch = hex(m0[7:4]);   10: ch = hex(m0[3:0]);
            11: ch = " "; 12: ch = "R"; 13: ch = "1"; 14: ch = "=";
            15: ch = hex(m1[31:28]); 16: ch = hex(m1[27:24]); 17: ch = hex(m1[23:20]); 18: ch = hex(m1[19:16]);
            19: ch = hex(m1[15:12]); 20: ch = hex(m1[11:8]);  21: ch = hex(m1[7:4]);   22: ch = hex(m1[3:0]);
            23: ch = 8'h0d; default: ch = 8'h0a;
        endcase
    end
    reg [9:0] sh = 10'h3ff;
    reg [3:0] nbit = 0;
    reg [6:0] baud = 0;
    reg tx = 1;
    always @(posedge clk_g) begin
        if (go && !busy) begin
            m0 <= d0; m1 <= d1; idx <= 0; busy <= 1; nbit <= 0; baud <= 0;
        end else if (busy) begin
            if (baud != 0)
                baud <= baud - 1;
            else begin
                baud <= 7'd103;                    // 12 MHz / 104 = 115385 baud
                if (nbit == 0) begin
                    sh <= {1'b1, ch, 1'b0};
                    tx <= 0;
                    nbit <= 9;
                end else begin
                    tx <= sh[1];
                    sh <= {1'b1, sh[9:1]};
                    nbit <= nbit - 1;
                    if (nbit == 1) begin
                        if (idx == 24) busy <= 0;
                        else idx <= idx + 1;
                    end
                end
            end
        end
    end
    assign uart_tx = tx;
endmodule
