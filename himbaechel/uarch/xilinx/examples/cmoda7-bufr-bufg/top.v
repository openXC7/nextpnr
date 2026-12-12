// A pad clock to a BUFG, in a design that also has a BUFR elsewhere.
//
// clk (L17, bank 14) goes to a BUFG; clk2 (C17, bank 16, another clock
// region) goes to a BUFR. With a BUFR anywhere in the design, the router
// used to take clk's way to the BUFG through an unused BUFR next to its pad
// (HCLK_IOI_RCLK_BEFORE_DIV -> BUFR -> CK_BUFRCLK), whose site nobody
// configured: on hardware that BUFG gets no clock. CI checks the FASM with
// .github/scripts/check-bufr-routethru.sh.
module top (
    input  wire clk,
    input  wire clk2,
    output wire [1:0] led
);
    wire clk_ibuf, clk_g, clk2_ibuf, clk_r;
    IBUF ibuf (.I(clk), .O(clk_ibuf));
    BUFG bufg (.I(clk_ibuf), .O(clk_g));
    IBUF ibuf2 (.I(clk2), .O(clk2_ibuf));
    BUFR #(.BUFR_DIVIDE("BYPASS")) bufr (.I(clk2_ibuf), .CE(1'b1), .CLR(1'b0), .O(clk_r));

    reg [23:0] cg = 0, cr = 0;
    always @(posedge clk_g) cg <= cg + 1;
    always @(posedge clk_r) cr <= cr + 1;
    assign led[0] = cg[23];
    assign led[1] = cr[23];
endmodule
