/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  The one place that talks to ABC (berkeley-abc, linked as a library when the build is given PHYSOPT_ABC_DIR): map a
 *  small network to LUTs for given arrival and required times.  See physopt.cc.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */
#ifndef XILINX_PHYSOPT_ABC_H
#define XILINX_PHYSOPT_ABC_H

#include <string>
#include <vector>

// Reads the BLIF network `blif_in`, maps it to LUTs of up to six inputs each costing `lut_delay` ns, for the arrival
// time of each input and the required time of each output (ns, in the order of the file's .inputs and .outputs), and
// writes the result to `blif_out`.  False, with the reason in `error`, if ABC is not built in or fails.
bool physopt_abc_map(const std::string &blif_in, const std::string &blif_out, double lut_delay,
                     const std::vector<double> &arrival, const std::vector<double> &required, std::string &error);

#endif
