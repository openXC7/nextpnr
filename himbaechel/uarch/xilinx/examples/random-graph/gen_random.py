#!/usr/bin/env python3
"""gen_random.py N WINDOW SEED > romgates.v: N flip-flops, each loaded from a LUT6 (random INIT) of 6 other
flip-flops.  An input is drawn within WINDOW indices of its own (WINDOW >= N: anywhere).  A random graph has Rent's
exponent near 1: no placement makes it local, so WINDOW = N is congested by construction, and a small WINDOW gives
the same size with locality a placer can find.  Written as LUT6 and FDRE primitives, so ABC never sees it."""
import random, sys
n, win, seed = int(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
rnd = random.Random(seed)
o = sys.stdout.write
o('// generated: gen_random.py %d %d %d\n' % (n, win, seed))
o('module romgates(input wire mainClk, input wire nrst, output reg [7:0] usrLed);\n  wire [%d:0] q, d;\n' % (n - 1))
def pick(i):
    if win >= n:
        j = rnd.randrange(n)
    else:
        j = (i + rnd.randint(-win, win)) % n
    return j
for i in range(n):
    ins = [pick(i) for _ in range(6)]
    o('  LUT6 #(.INIT(64\'h%016x)) u_l%d (.O(d[%d]), .I0(q[%d]), .I1(q[%d]), .I2(q[%d]), .I3(q[%d]), .I4(q[%d]), .I5(q[%d]));\n'
      % (rnd.getrandbits(64), i, i, *ins))
    o('  FDRE #(.INIT(1\'b%d)) u_f%d (.Q(q[%d]), .C(mainClk), .CE(1\'b1), .R(!nrst), .D(d[%d]));\n' % (rnd.getrandbits(1), i, i, i))
o('  integer k;\n  always @(posedge mainClk) begin\n    for (k = 0; k < 8; k = k + 1) usrLed[k] <= ^(q >> (k * %d));\n  end\nendmodule\n' % (n // 8))
