/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  ABC's LUT mapper as a library call, for physopt.cc.  Kept apart from nextpnr's headers: ABC's are C headers with
 *  macros of their own.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */
#include "physopt_abc.h"

#include <cstdio>
#include <fstream>

#ifdef NEXTPNR_PHYSOPT_ABC

#include "base/abc/abc.h"
#include "base/io/ioAbc.h"
#include "base/main/main.h"

bool physopt_abc_map(const std::string &blif_in, const std::string &blif_out, double lut_delay,
                     const std::vector<double> &arrival, const std::vector<double> &required, std::string &error)
{
    using namespace ABC_NAMESPACE;
    static bool started = false;
    if (!started) {
        Abc_Start();
        started = true;
    }
    Abc_Frame_t *abc = Abc_FrameGetGlobalFrame();
    Abc_FrameSetBatchMode(1); // or ABC appends every command to ./abc.history

    const std::string lib = blif_in + ".lut";
    {
        std::ofstream os(lib);
        os.setf(std::ios::fixed);
        os.precision(4);
        for (int k = 1; k <= 6; k++)
            os << k << " 1.00 " << lut_delay << "\n";
    }
    auto run = [&](const std::string &cmd) {
        if (Cmd_CommandExecute(abc, cmd.c_str()) == 0)
            return true;
        error = "abc failed on: " + cmd;
        return false;
    };
    bool ok = run("read_blif " + blif_in) && run("read_lut " + lib) && run("strash");
    std::remove(lib.c_str());
    if (!ok)
        return false;

    Abc_Ntk_t *ntk = Abc_FrameReadNtk(abc);
    if (ntk == nullptr || Abc_NtkCiNum(ntk) != int(arrival.size()) || Abc_NtkCoNum(ntk) != int(required.size())) {
        error = "abc's network does not have the inputs and outputs it was given";
        return false;
    }
    double latest = 0;
    for (double r : required)
        latest = r > latest ? r : latest;
    Abc_NtkTimeSetDefaultArrival(ntk, 0.0f, 0.0f);
    Abc_NtkTimeSetDefaultRequired(ntk, float(latest), float(latest));
    for (int i = 0; i < int(arrival.size()); i++)
        Abc_NtkTimeSetArrival(ntk, Abc_ObjId(Abc_NtkCi(ntk, i)), float(arrival[i]), float(arrival[i]));
    for (int i = 0; i < int(required.size()); i++)
        Abc_NtkTimeSetRequired(ntk, Abc_ObjId(Abc_NtkCo(ntk, i)), float(required[i]), float(required[i]));

    // Structural choices for the mapper, then the mapping itself: depth first against the times above, with area
    // recovered where there is slack.
    Abc_Ntk_t *before = Abc_NtkDup(ntk);
    if (!(run("dch -f") && run("if -K 6 -C 16") && run("write_blif " + blif_out))) {
        Abc_NtkDelete(before);
        return false;
    }
    // The cover as written is proven the same function as the window it was given (a SAT miter), not only sampled.
    Abc_Ntk_t *after = Io_Read(const_cast<char *>(blif_out.c_str()), IO_FILE_BLIF, 1, 0);
    Abc_Ntk_t *miter = after != nullptr ? Abc_NtkMiter(before, after, 1, 0, 0, 0) : nullptr;
    int same = 0; // 1: proven the same, 0: differs, -1: undecided
    if (miter != nullptr) {
        same = Abc_NtkMiterIsConstant(miter);
        if (same == -1)
            same = Abc_NtkMiterSat(miter, 100000, 0, 0, nullptr, nullptr);
        Abc_NtkDelete(miter);
    }
    Abc_NtkDelete(before);
    if (after != nullptr)
        Abc_NtkDelete(after);
    if (same != 1) {
        error = same == 0 ? "abc's cover is not the same function" : "abc could not prove its cover the same function";
        return false;
    }
    return true;
}

#else

bool physopt_abc_map(const std::string &, const std::string &, double, const std::vector<double> &,
                     const std::vector<double> &, std::string &error)
{
    error = "this nextpnr was built without ABC (configure with -DPHYSOPT_ABC_DIR=<abc checkout holding libabc.a>)";
    return false;
}

#endif
