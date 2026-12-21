// openXC7/nextpnr#15's reproducer, on the Cmod A7-35T (xc7a35tcpg236-1):
// IBUFDS -> BUFMR -> BUFIO (bit clock) for an IDDR, and BUFR / 4 (byte
// clock) for the logic behind it and a counter. Only for comparing bits
// with Vivado: the board has no differential clock on L17/K17.
module top (
    input  wire clk_p, clk_n,
    input  wire din,
    output wire [1:0] led,
    output wire led0_r
);
    wire clk_i, clk_mr, clk_io, clk_div;
    IBUFDS ibufds (.I(clk_p), .IB(clk_n), .O(clk_i));
    BUFMR bufmr (.I(clk_i), .O(clk_mr));
    BUFIO bufio (.I(clk_mr), .O(clk_io));
    BUFR #(.BUFR_DIVIDE("4")) bufr (.I(clk_mr), .CE(1'b1), .CLR(1'b0), .O(clk_div));

    wire q1, q2;
    IDDR #(.DDR_CLK_EDGE("SAME_EDGE_PIPELINED")) iddr (
        .C(clk_io), .CE(1'b1), .D(din), .R(1'b0), .S(1'b0), .Q1(q1), .Q2(q2));

    reg [1:0] r = 0;
    reg [23:0] cnt = 0;
    always @(posedge clk_div) begin
        r <= {q2, q1};
        cnt <= cnt + 1;
    end
    assign led = r;
    assign led0_r = cnt[23];
endmodule
