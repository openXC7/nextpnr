/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2019-2023  gatecat <gatecat@ds0.me>
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *  WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *  MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *  ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *  WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *  ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *  OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 */

#include <algorithm>
#include <boost/algorithm/string.hpp>
#include <cmath>
#include <fstream>
#include <functional>
#include <limits>
#include <regex>

#include "extra_data.h"
#include "himbaechel_api.h"
#include "log.h"
#include "nextpnr.h"
#include "util.h"

#include "xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

void XilinxImpl::parse_xdc(const std::string &filename)
{
    auto in = open_ifstream_and_log_error(filename, "XDC file");
    log_info("Parsing XDC file...\n");
    std::string line;
    std::string linebuf;
    int lineno = 0;
    int continuation_lines = 0;
    unsigned num_errors = 0;
    int missing_targets = 0;

    auto isempty = [](const std::string &str) {
        return std::all_of(str.begin(), str.end(), [](char c) { return std::isspace(c); });
    };
    auto strip_quotes = [&](const std::string &str) {
        if (str.at(0) == '"') {
            const bool is_closed = str.size() >= 2 && str.back() == '"';
            if (!is_closed)
                log_error("unbalanced quote in '%s' (on line %d)\n", str.c_str(), lineno);
            return str.substr(1, str.size() - 2);
        } else if (str.at(0) == '{') {
            const bool is_closed = str.size() >= 2 && str.back() == '}';
            if (!is_closed)
                log_error("unbalanced brace in '%s' (on line %d)\n", str.c_str(), lineno);
            return str.substr(1, str.size() - 2);
        } else {
            return str;
        }
    };
    // A word that starts with a quote runs to the next quote, spaces, braces and brackets included, as Tcl reads
    // it: LOCK_PINS "I0:A6 I1:A5" or -dict "IOSTANDARD LVDS_25 DIFF_TERM TRUE" was split at its spaces. A quote
    // inside a word, or inside braces or brackets, is an ordinary character, as before.
    auto split_to_args = [&](const std::string &str, bool group_brackets) {
        std::vector<std::string> split_args;
        std::string buffer;
        auto flush = [&]() {
            if (!buffer.empty())
                split_args.push_back(buffer);
            buffer.clear();
        };
        int brcount = 0;
        bool quoted = false;
        for (char c : str) {
            const bool inside_a_quoted_word = quoted;
            if (inside_a_quoted_word) {
                const bool closes_the_quote = c == '"';
                if (closes_the_quote)
                    quoted = false;
                buffer += c;
                continue;
            }
            const bool opens_a_quoted_word = group_brackets && c == '"' && brcount == 0 && buffer.empty();
            if (opens_a_quoted_word) {
                quoted = true;
                buffer += c;
                continue;
            }
            if ((c == '[' || c == '{') && group_brackets) {
                ++brcount;
            }
            if ((c == ']' || c == '}') && group_brackets) {
                --brcount;
                buffer += c;
                if (brcount == 0)
                    flush();
                continue;
            }
            if (std::isspace(c)) {
                if (brcount == 0) {
                    flush();
                    continue;
                }
            }
            buffer += c;
        }
        const bool quote_left_open = quoted;
        if (quote_left_open)
            log_error("unbalanced quote in '%s' (on line %d)\n", str.c_str(), lineno);
        flush();
        return split_args;
    };

    // Tcl words: {...} and "..." group, and brackets stay in a name such as g[3].q.
    // A brace or a quote that never closes used to become a missing target and
    // stay silent (`{a {b}` looked up a port named `{b`).
    auto tcl_words = [&](const std::string &str) {
        std::vector<std::string> words;
        std::string word;
        int depth = 0;
        bool quoted = false;
        for (char c : str) {
            // A quote and a brace are different characters. Brace tests use the
            // quote state from before this character, which is what a group
            // sees.
            const bool was_quoted = quoted;
            const bool quote_toggles = (c == '"') && (depth == 0);
            if (quote_toggles)
                quoted = !quoted;
            const bool brace_opens = (c == '{') && !was_quoted;
            if (brace_opens)
                depth++;
            const bool brace_closes = (c == '}') && !was_quoted;
            if (brace_closes) {
                const bool brace_closes_nothing = depth == 0;
                if (brace_closes_nothing)
                    log_error("unbalanced brace in '%s' (on line %d)\n", str.c_str(), lineno);
                depth--;
            }
            const bool separates_words = std::isspace(c) && (depth == 0) && !quoted;
            const bool word_continues = !separates_words;
            if (word_continues)
                word += c;
            const bool flush_pending_word = separates_words && !word.empty();
            if (flush_pending_word) {
                words.push_back(word);
                word.clear();
            }
        }
        const bool trailing_word = !word.empty();
        if (trailing_word)
            words.push_back(word);
        const bool quote_left_open = quoted;
        if (quote_left_open)
            log_error("unbalanced quote in '%s' (on line %d)\n", str.c_str(), lineno);
        const bool brace_left_open = depth != 0;
        if (brace_left_open)
            log_error("unbalanced brace in '%s' (on line %d)\n", str.c_str(), lineno);
        return words;
    };

    // One positional object name. A second positional word is what Vivado
    // reports as "Too many positional options"; report it the same way, with
    // the line. A word that starts with '-' is an option (-quiet,
    // -hierarchical, -filter <expr>, -of <expr>), not a name: board files use
    // those, and this reader does not evaluate a filter.
    auto positional_name = [&](const std::vector<std::string> &split) {
        std::string name;
        bool got_name = false;
        for (size_t i = 1; i < split.size(); i++) {
            const std::string &word = split.at(i);
            const bool is_option = !word.empty() && word.front() == '-';
            if (is_option) {
                const bool option_takes_a_value = word == "-filter" || word == "-of" || word == "-of_objects";
                const bool value_follows = option_takes_a_value && (i + 1) < split.size();
                if (value_follows)
                    i++;
                continue;
            }
            const bool already_have_a_name = got_name;
            if (already_have_a_name)
                log_error("too many positional options when parsing '%s' (on line %d)\n", word.c_str(), lineno);
            name = word;
            got_name = true;
        }
        return name;
    };

    // Vivado calls a one-bit vector port "a[0]", but the JSON frontend
    // collapses a width-1, offset-0 vector to the bare name "a", because
    // yosys' JSON carries nothing that tells `wire [0:0] a` apart from
    // `wire a`.  An XDC written against Vivado names therefore misses such
    // a port.  Strip a trailing "[0]" so the lookup can retry.
    //  (Port of nextpnr-xilinx b257be4d.)
    auto debus_zero = [](const std::string &str) {
        bool ends_with_bit_zero = str.size() > 3 && str.compare(str.size() - 3, 3, "[0]") == 0;
        if (ends_with_bit_zero)
            return str.substr(0, str.size() - 3);
        return std::string();
    };
    auto get_cells = [&](std::string str) {
        std::vector<CellInfo *> tgt_cells;
        if (str.empty() || str.front() != '[')
            log_error("failed to parse target (on line %d)\n", lineno);
        str = str.substr(1, str.size() - 2);
        // as in Vivado, {a b} or "a b" is one word that holds one name or a list of names
        auto split = tcl_words(str);
        if (split.size() < 1)
            log_error("failed to parse target (on line %d)\n", lineno);
        // get_ports names a top-level port, whose pad cell carries the property;
        // get_cells names a cell outright, which is how a design pins a hard
        // block -- an MMCM, a clock buffer, a transceiver -- to the site that
        // is known to work for it.
        bool is_supported_selector = split.front() == "get_ports" || split.front() == "get_cells";
        if (!is_supported_selector)
            log_error("targets other than 'get_ports' or 'get_cells' are not supported (on line %d)\n", lineno);
        if (split.size() < 2)
            log_error("failed to parse target (on line %d)\n", lineno);
        std::string target_word;
        if (split.front() == "get_cells") {
            int cursor = 1;
            while (cursor < int(split.size()) && !split.at(cursor).empty() && split.at(cursor).at(0) == '-') {
                if (split.at(cursor) == "-hier") {
                    ++cursor;
                    continue;
                }
                log_nonfatal_error("unsupported get_cells option '%s' (on line %d)\n", split.at(cursor).c_str(), lineno);
                num_errors++;
                return tgt_cells;
            }
            if (cursor >= int(split.size())) {
                log_nonfatal_error("failed to parse get_cells target (on line %d)\n", lineno);
                num_errors++;
                return tgt_cells;
            }
            bool single_name_follows_options = (cursor + 1) == int(split.size());
            if (!single_name_follows_options) {
                log_nonfatal_error("unsupported get_cells selector form '%s' (on line %d)\n", str.c_str(), lineno);
                num_errors++;
                return tgt_cells;
            }
            target_word = split.at(cursor);
        } else {
            target_word = positional_name(split);
            // Options and no name: the same as a filter this reader does not
            // evaluate. Nothing is selected, and that is not an error.
            const bool options_and_no_name = target_word.empty();
            if (options_and_no_name)
                return tgt_cells;
        }
        for (const std::string &target_name : tcl_words(strip_quotes(target_word))) {
            IdString cellname = ctx->id(target_name);
            if (!ctx->cells.count(cellname)) {
                std::string base = debus_zero(target_name);
                bool debussed_name_exists = !base.empty() && ctx->cells.count(ctx->id(base));
                if (debussed_name_exists)
                    cellname = ctx->id(base);
            }
            const bool cell_is_known = ctx->cells.count(cellname) != 0;
            if (cell_is_known) {
                CellInfo *cell = ctx->cells.at(cellname).get();
                // `{a a}` used to append the cell twice, and set_property then
                // reported "found multiple properties" for the one cell.
                const bool already_listed = std::find(tgt_cells.begin(), tgt_cells.end(), cell) != tgt_cells.end();
                const bool keep_this_one = !already_listed;
                if (keep_this_one)
                    tgt_cells.push_back(cell);
            } else {
                // A board-level XDC legitimately constrains every pin of the
                // board while a design uses a subset, so a miss is not an error:
                // stay silent like other arches do, and itemise only in verbose
                // mode.  (Port of nextpnr-xilinx 3da43687/555d326c.)
                missing_targets++;
                if (ctx->verbose)
                    log_info("%s: no cell named '%s' (on line %d) - this target is ignored\n", split.front().c_str(),
                             cellname.c_str(ctx), lineno);
            }
        }
        return tgt_cells;
    };

    auto get_nets = [&](std::string str) {
        std::vector<NetInfo *> tgt_nets;
        if (str.empty())
            return tgt_nets;
        if (str.front() != '[' || str.back() != ']')
            log_error("failed to parse target '%s' (on line %d)\n", str.c_str(), lineno);
        str = str.substr(1, str.size() - 2);
        auto split = tcl_words(str);
        if (split.size() < 1)
            log_error("failed to parse target (on line %d)\n", lineno);
        if (split.front() != "get_ports" && split.front() != "get_nets")
            log_error("targets other than 'get_ports' or 'get_nets' are not supported (on line %d)\n", lineno);
        if (split.size() < 2)
            log_error("failed to parse target (on line %d)\n", lineno);
        std::string target_word = positional_name(split);
        const bool options_and_no_name = target_word.empty();
        if (options_and_no_name)
            return tgt_nets;
        auto push_net = [&](NetInfo *net) {
            // Two names of one net (`{clk clk_alias}`, or `{clk clk}`) used to
            // append it twice, and create_clock then reported "found multiple
            // clock constraints" on that one net. Keep the first.
            const bool already_listed = std::find(tgt_nets.begin(), tgt_nets.end(), net) != tgt_nets.end();
            const bool keep_this_one = !already_listed;
            if (keep_this_one)
                tgt_nets.push_back(net);
        };
        for (std::string name : tcl_words(strip_quotes(target_word))) {
            IdString netname = ctx->id(name);
            NetInfo *maybe_net = ctx->getNetByAlias(netname);
            if (maybe_net == nullptr) {
                // Retry with a trailing "[0]" stripped (see debus_zero above).
                std::string base = debus_zero(name);
                if (!base.empty())
                    maybe_net = ctx->getNetByAlias(ctx->id(base));
            }
            if (maybe_net != nullptr) {
                push_net(maybe_net);
                continue;
            }
            // Also test the lowercase variant, for better interoperability with synthesis tools
            boost::algorithm::to_lower(name);
            netname = ctx->id(name);
            maybe_net = ctx->getNetByAlias(netname);
            if (maybe_net != nullptr)
                push_net(maybe_net);
            else {
                missing_targets++;
                if (ctx->verbose)
                    log_info("%s: no net or port named '%s' (on line %d) - this target is ignored\n",
                             split.front().c_str(), netname.c_str(ctx), lineno);
            }
        }
        return tgt_nets;
    };

    // A net by name, without interning the name: a set_clock_groups or set_false_path that names no net of the
    // design leaves the IdString table as it was. As get_nets does: a trailing "[0]" stripped, then lowercase.
    auto find_net = [&](std::string name) -> NetInfo * {
        auto by_name = [&](const std::string &str) -> NetInfo * {
            auto known = ctx->idstring_str_to_idx->find(str);
            const bool is_interned = known != ctx->idstring_str_to_idx->end();
            return is_interned ? ctx->getNetByAlias(IdString(known->second)) : nullptr;
        };
        NetInfo *net = by_name(name);
        const bool try_debussed = net == nullptr && !debus_zero(name).empty();
        if (try_debussed)
            net = by_name(debus_zero(name));
        const bool try_lowercase = net == nullptr;
        if (try_lowercase) {
            boost::algorithm::to_lower(name);
            net = by_name(name);
        }
        return net;
    };

    // The clocks of a -group, -from or -to: [get_clocks <names>] (a create_clock -name, or a net name: Vivado names
    // a clock without -name after its source, and a generated clock after the net it drives),
    // [get_clocks -of [get_nets|get_ports <names>]] (the clock a net carries), [get_clocks] (every clock), a bare
    // list of clock names; -include_generated_clocks and -quiet. False, with what is not taken, for another form.
    auto select_clocks = [&](const std::string &sel, XdcClockSet &clocks, std::string &unsupported) {
        const bool is_command = sel.size() >= 2 && sel.front() == '[' && sel.back() == ']';
        // brackets group here: -of [get_nets <name>] is one word
        const std::vector<std::string> words =
                is_command ? split_to_args(sel.substr(1, sel.size() - 2), true) : tcl_words(strip_quotes(sel));
        int cursor = 0;
        if (is_command) {
            const bool is_get_clocks = !words.empty() && words.front() == "get_clocks";
            if (!is_get_clocks) {
                unsupported = "selector '" + sel + "' (only get_clocks)";
                return false;
            }
            cursor = 1;
        }
        bool has_names = false;
        for (; cursor < int(words.size()); cursor++) {
            const std::string &w = words.at(cursor);
            const bool is_quiet = w == "-quiet";
            const bool is_generated = w == "-include_generated_clocks";
            const bool is_of = (w == "-of" || w == "-of_objects") && cursor + 1 < int(words.size());
            if (is_quiet)
                continue;
            if (is_generated) {
                clocks.with_generated = true;
                continue;
            }
            if (is_of) {
                const std::string &obj = words.at(++cursor);
                const bool obj_is_command = obj.size() >= 2 && obj.front() == '[' && obj.back() == ']';
                const std::vector<std::string> obj_words =
                        obj_is_command ? tcl_words(obj.substr(1, obj.size() - 2)) : std::vector<std::string>();
                const bool names_nets =
                        !obj_words.empty() && (obj_words.front() == "get_nets" || obj_words.front() == "get_ports");
                if (!names_nets) {
                    unsupported = "selector '" + sel + "' (-of takes get_nets or get_ports)";
                    return false;
                }
                for (size_t k = 1; k < obj_words.size(); k++) {
                    const std::string &ow = obj_words.at(k);
                    const bool is_option = !ow.empty() && ow.front() == '-';
                    const bool is_flat_option = ow == "-quiet" || ow == "-hier" || ow == "-hierarchical";
                    const bool is_unsupported_option = is_option && !is_flat_option;
                    if (is_unsupported_option) {
                        unsupported = "selector '" + sel + "' (option " + ow + ")";
                        return false;
                    }
                    if (is_option)
                        continue;
                    for (const std::string &name : tcl_words(strip_quotes(ow))) {
                        NetInfo *net = find_net(name);
                        const bool is_missing = net == nullptr;
                        if (is_missing)
                            log_warning("%s: no net or port named '%s' (on line %d)\n", sel.c_str(), name.c_str(),
                                        lineno);
                        else
                            clocks.nets.push_back(net->name);
                    }
                }
                has_names = true;
                continue;
            }
            const bool is_other_option = !w.empty() && w.front() == '-';
            if (is_other_option) {
                unsupported = "selector '" + sel + "' (option " + w + ")";
                return false;
            }
            for (const std::string &name : tcl_words(strip_quotes(w))) {
                const bool is_glob = name.find_first_of("*?") != std::string::npos;
                if (is_glob) {
                    unsupported = "selector '" + sel + "' (a wildcard)";
                    return false;
                }
                auto named = xdc_clock_names.find(name);
                const bool is_clock_name = named != xdc_clock_names.end();
                NetInfo *net = is_clock_name ? nullptr : find_net(name);
                const bool is_net_name = net != nullptr;
                if (is_clock_name)
                    clocks.nets.insert(clocks.nets.end(), named->second.begin(), named->second.end());
                else if (is_net_name)
                    clocks.nets.push_back(net->name);
                else
                    log_warning("%s: no clock named '%s' (on line %d)\n", sel.c_str(), name.c_str(), lineno);
            }
            has_names = true;
        }
        // get_clocks with no name: every clock
        const bool every_clock = is_command && !has_names;
        if (every_clock)
            clocks.complement = true;
        return true;
    };

    while (std::getline(in, line)) {
        lineno += 1 + continuation_lines;
        continuation_lines = 0;
        // A backslash at the end of a line continues the command on the next line, as Vivado reads an XDC file: the
        // backslash and the newline become a space. Vivado takes any backslash there, also the second of two and the
        // last character of the file. At the end of a comment it continues the comment, and the next line is comment
        // too: the backslash is looked for in the line as read, before the comment is cut. The messages name the line
        // the command starts on.
        auto continuation_at = [](const std::string &str) {
            const size_t end = str.find_last_not_of('\r');
            const bool ends_with_a_backslash = end != std::string::npos && str.at(end) == '\\';
            return ends_with_a_backslash ? end : std::string::npos;
        };
        bool in_a_comment = false;
        // Cuts a line as read to what it adds to the command: no comment, and no backslash that continues it. True if
        // the next line belongs to this command, or to its comment.
        auto cut = [&](std::string &str) {
            const size_t backslash = continuation_at(str);
            const bool goes_on = backslash != std::string::npos;
            const bool comment_goes_on = in_a_comment;
            if (comment_goes_on) {
                str.clear();
                return goes_on;
            }
            // Trim comments, from # until end of the line
            const size_t cstart = str.find('#');
            const bool has_a_comment = cstart != std::string::npos;
            if (has_a_comment)
                str = str.substr(0, cstart);
            in_a_comment = has_a_comment;
            const bool command_goes_on = goes_on && !has_a_comment;
            if (command_goes_on)
                str = str.substr(0, backslash) + " ";
            return goes_on;
        };
        bool continues = cut(line);
        std::string next;
        while (continues && std::getline(in, next)) {
            ++continuation_lines;
            // the spaces and tabs that start the next line go too: one space in all, also inside braces or quotes
            next.erase(0, next.find_first_not_of(" \t"));
            continues = cut(next);
            line += next;
        }
        if (isempty(line))
            continue;
        // a ';' ends a Tcl command; the Digilent master XDCs end every line with one
        const size_t last = line.find_last_not_of(" \t\r");
        const bool ends_with_semicolon = line.at(last) == ';';
        if (ends_with_semicolon)
            line = line.substr(0, last);

        std::vector<std::string> arguments = split_to_args(line, true);
        if (arguments.empty())
            continue;
        std::string &cmd = arguments.front();

        if (cmd == "set_property") {
            std::vector<std::pair<std::string, std::string>> arg_pairs;
            if (arguments.size() < 4) {
                log_nonfatal_error("expected at least four arguments to 'set_property' (on line %d)\n", lineno);
                num_errors++;
                goto nextline;
            } else if (arguments.at(1) == "-dict") {
                // a Tcl list: a value in braces or quotes is one word, spaces and all
                std::vector<std::string> dict_args = tcl_words(strip_quotes(arguments.at(2)));
                if ((dict_args.size() % 2) != 0) {
                    log_nonfatal_error("expected an even number of argument for dictionary (on line %d)\n", lineno);
                    num_errors++;
                    goto nextline;
                }
                arg_pairs.reserve(dict_args.size() / 2);
                for (int cursor = 0; cursor + 1 < int(dict_args.size()); cursor += 2) {
                    arg_pairs.emplace_back(std::move(dict_args.at(cursor)), std::move(dict_args.at(cursor + 1)));
                }
            } else {
                arg_pairs.emplace_back(std::move(arguments.at(1)), std::move(arguments.at(2)));
            }
            // Vivado reads {TRUE}, "TRUE" and TRUE as one value. Kept with its braces or quotes, a value
            // read as another one: DIFF_TERM {TRUE} as false, PACKAGE_PIN "E3" as a package pin named "E3".
            for (auto &pair : arg_pairs)
                pair.second = strip_quotes(pair.second);
            // Warning : ug835 has lowercase example, so probably supporting lowercase too is needed
            if (arg_pairs.size() == 1 && arg_pairs.front().first == "INTERNAL_VREF") { // get_iobanks not supported
                log_warning("INTERNAL_VREF isn't supported, ignoring (on line %d)\n", lineno);
                continue;
            }
            // A slave bank of a DCI cascade leaves its own VRN and VRP pins unconnected, or uses them as I/O.
            // Were the constraint ignored, each of them would calibrate against those pins, not the master's resistors.
            // Vivado reads property names in any case, and a -dict can carry it among other properties.
            const bool sets_dci_cascade = std::any_of(
                    arg_pairs.begin(), arg_pairs.end(), [](const std::pair<std::string, std::string> &pair) {
                        return boost::algorithm::to_upper_copy(pair.first) == "DCI_CASCADE";
                    });
            if (sets_dci_cascade)
                log_error("DCI_CASCADE isn't supported: each bank with DCI standards uses its own VRN and VRP pins (on "
                          "line %d)\n",
                          lineno);
            if (arguments.at(3).size() > 2 && arguments.at(3) == "[current_design]") {
                log_warning("[current_design] isn't supported, ignoring (on line %d)\n", lineno);
                continue;
            }
            // All remaining arguments are supposed to designate cells
            std::vector<CellInfo *> dest;
            for (int cursor = 3; cursor < int(arguments.size()); cursor++) {
                // A property on get_nets or get_pins (MARK_DEBUG, CLOCK_DEDICATED_ROUTE: an XDC
                // shared with Vivado has many) is skipped with a warning, as an unsupported
                // command is. Vivado applies neither LOC nor BEL on get_pins, nor PACKAGE_PIN on
                // get_nets. Not IS_INVERTED, which Vivado applies on get_pins: skipping it would
                // build another circuit.
                const std::string &target = arguments.at(cursor);
                const bool target_is_a_command = target.size() >= 2 && target.front() == '[' && target.back() == ']';
                const std::vector<std::string> target_words = target_is_a_command
                                                                      ? tcl_words(target.substr(1, target.size() - 2))
                                                                      : std::vector<std::string>();
                const bool targets_get_nets_or_get_pins =
                        !target_words.empty() &&
                        (target_words.front() == "get_nets" || target_words.front() == "get_pins");
                if (targets_get_nets_or_get_pins) {
                    std::string names;
                    for (const auto &pair : arg_pairs) {
                        const std::string property = boost::algorithm::to_upper_copy(pair.first);
                        const bool skipping_it_changes_the_logic = property == "IS_INVERTED";
                        if (skipping_it_changes_the_logic)
                            log_error("set_property %s on %s is not supported: set the cell's IS_*_INVERTED "
                                      "parameter instead (on line %d)\n",
                                      pair.first.c_str(), target.c_str(), lineno);
                        names += (names.empty() ? "" : " ") + pair.first;
                    }
                    log_warning("ignoring set_property %s on %s: only get_ports and get_cells targets are supported "
                                "(on line %d)\n",
                                names.c_str(), target.c_str(), lineno);
                    continue;
                }
                std::vector<CellInfo *> dest_loc = get_cells(target);
                // misses are reported (verbose-only) inside get_cells now
                dest.insert(dest.end(), dest_loc.begin(), dest_loc.end());
            }
            auto normalize_pull_value = [](const std::string &raw) { return boost::algorithm::to_upper_copy(raw); };
            for (auto c : dest) {
                for (const auto &pair : arg_pairs) {
                    if (ctx->debug)
                        log_info("applying property '%s' = '%s' to cell '%s' (on line %d)\n", pair.first.c_str(),
                                 pair.second.c_str(), c->name.c_str(ctx), lineno);
                    // Vivado's PULLUP/PULLDOWN/KEEPER TRUE (UG912) select the pull resistor of the
                    // pad, as PULLTYPE does: the bitstream writer reads PULLTYPE only, and without
                    // this an open-drain bus that relies on the pull-up (I2C) floats.
                    const std::string property = boost::algorithm::to_upper_copy(pair.first);
                    const bool is_pull_property =
                            property == "PULLUP" || property == "PULLDOWN" || property == "KEEPER";
                    if (is_pull_property) {
                        const std::string value = normalize_pull_value(pair.second);
                        const bool enabled = value == "TRUE" || value == "1";
                        const bool disabled = value == "FALSE" || value == "0";
                        const bool invalid_pull_value = !enabled && !disabled;
                        if (invalid_pull_value) {
                            log_nonfatal_error("set_property %s expects TRUE or FALSE, not '%s' (on line %d)\n",
                                               pair.first.c_str(), pair.second.c_str(), lineno);
                            num_errors++;
                            continue;
                        }
                        if (disabled)
                            continue;
                        auto pulltype = c->attrs.find(id_PULLTYPE);
                        const bool other_pull = pulltype != c->attrs.end() &&
                                                normalize_pull_value(pulltype->second.as_string()) != property;
                        if (other_pull) {
                            log_nonfatal_error("cell '%s' has PULLTYPE %s, and set_property %s TRUE (on line %d)\n",
                                               c->name.c_str(ctx), pulltype->second.as_string().c_str(),
                                               pair.first.c_str(), lineno);
                            num_errors++;
                            continue;
                        }
                        c->attrs[id_PULLTYPE] = property;
                        continue;
                    }
                    const bool is_pulltype = property == "PULLTYPE";
                    IdString id_prop = is_pulltype ? id_PULLTYPE : ctx->id(pair.first);
                    const std::string prop_value = is_pulltype ? normalize_pull_value(pair.second) : pair.second;
                    auto existing = c->attrs.find(id_prop);
                    const bool has_existing_prop = existing != c->attrs.end();
                    if (has_existing_prop) {
                        // PULLTYPE set again to the pull a PULLUP/PULLDOWN/KEEPER TRUE already selected.
                        const bool same_pulltype =
                                is_pulltype && normalize_pull_value(existing->second.as_string()) == prop_value;
                        if (!same_pulltype) {
                            log_nonfatal_error("found multiple properties '%s' for cell '%s' (on line %d)\n",
                                               pair.first.c_str(), c->name.c_str(ctx), lineno);
                            num_errors++;
                            continue;
                        }
                    }
                    c->attrs[id_prop] = prop_value;
                    if (pair.first == "PACKAGE_PIN")
                        c->attrs[id_LOC] = std::string(pair.second);
                }
            }
        } else if (cmd == "create_clock") {
            double period = 0;
            bool got_period = false;
            std::string clock_name;
            int cursor = 1;
            for (cursor = 1; cursor < int(arguments.size()); cursor++) {
                std::string opt = arguments.at(cursor);
                if (opt == "-add") {
                    log_warning("ignoring unsupported XDC option '%s' (on line %d)\n", opt.c_str(), lineno);
                } else if (opt == "-name") {
                    // the name get_clocks finds the clock by; without it, Vivado names a clock after its source,
                    // which get_clocks finds as a net name
                    const bool has_value = cursor + 1 < int(arguments.size());
                    if (!has_value)
                        log_error("create_clock -name without a value (on line %d)\n", lineno);
                    clock_name = strip_quotes(arguments.at(++cursor));
                } else if (opt == "-waveform") {
                    log_warning("ignoring unsupported XDC option '%s' (on line %d)\n", opt.c_str(), lineno);
                    cursor++;
                } else if (opt == "-period") {
                    const bool has_value = cursor + 1 < int(arguments.size());
                    if (!has_value)
                        log_error("create_clock -period without a value (on line %d)\n", lineno);
                    cursor++;
                    try {
                        period = std::stod(arguments.at(cursor));
                    } catch (const std::logic_error &) {
                        log_error("create_clock -period '%s' is not a number (on line %d)\n",
                                  arguments.at(cursor).c_str(), lineno);
                    }
                    // As in Vivado, the period is more than 0 ns: the timing analysis has no use for another one (and
                    // std::stod also reads "nan" and "inf")
                    const bool is_positive = std::isfinite(period) && period > 0;
                    const bool is_not_positive = !is_positive;
                    if (is_not_positive)
                        log_error("create_clock -period '%s' is not a positive number (on line %d)\n",
                                  arguments.at(cursor).c_str(), lineno);
                    got_period = true;
                } else
                    break;
            }
            if (!got_period) {
                log_nonfatal_error("found create_clock without period (on line %d)\n", lineno);
                num_errors++;
                goto nextline;
            }
            // All remaining arguments are supposed to designate ports/nets
            std::vector<NetInfo *> dest;
            if (cursor >= int(arguments.size())) {
                // virtual clock (no target ports/nets): not supported; skip it
                // instead of silently constraining nothing
                log_warning("ignoring virtual clock (unsupported, on line %d)\n", lineno);
                goto nextline;
            }
            for (; cursor < (int)arguments.size(); cursor++) {
                std::vector<NetInfo *> dest_loc = get_nets(arguments.at(cursor));
                if (dest_loc.empty())
                    log_warning("create_clock: target %s matched nothing, so the %.3f ns constraint "
                                "was NOT applied (on line %d). The clock domain keeps the default "
                                "target and will be reported as meeting timing at that default.\n",
                                arguments.at(cursor).c_str(), period, lineno);
                dest.insert(dest.end(), dest_loc.begin(), dest_loc.end());
            }
            for (auto n : dest) {
                if (ctx->debug)
                    log_info("applying clock period constraint on net '%s' (on line %d)\n", n->name.c_str(ctx), lineno);
                if (n->clkconstr.get() != nullptr) {
                    log_nonfatal_error("found multiple clock constraints on net '%s' (on line %d)\n",
                                       n->name.c_str(ctx), lineno);
                    num_errors++;
                }
                n->clkconstr = std::unique_ptr<ClockConstraint>(new ClockConstraint);
                n->clkconstr->period = DelayPair(ctx->getDelayFromNS(period));
                n->clkconstr->high = DelayPair(ctx->getDelayFromNS(period / 2));
                n->clkconstr->low = DelayPair(ctx->getDelayFromNS(period / 2));
            }
            const bool is_named = !clock_name.empty();
            if (is_named) {
                auto &named_nets = xdc_clock_names[clock_name];
                for (auto n : dest)
                    named_nets.push_back(n->name);
            }
        } else if (cmd == "set_clock_uncertainty") {
            // set_clock_uncertainty [-setup] [-hold] <ns> <clocks, nets or ports>: the clock's capture edge moves
            // earlier (setup) or later (hold) by that time in the timing analysis (common/kernel/timing.cc reads
            // NEXTPNR_CLK_UNCERTAINTY_SETUP and NEXTPNR_CLK_UNCERTAINTY_HOLD, in ps). Without -setup and -hold it is
            // both. The inter-clock form (-from, -to) is not read: its paths stay as they were.
            bool want_setup = false, want_hold = false, got_value = false, inter_clock = false;
            double uncertainty = 0;
            std::vector<std::string> targets;
            for (int c = 1; c < int(arguments.size()); c++) {
                const std::string &a = arguments.at(c);
                if (a == "-setup") {
                    want_setup = true;
                } else if (a == "-hold") {
                    want_hold = true;
                } else if (a == "-from" || a == "-to") {
                    inter_clock = true;
                    c++;
                } else if (a == "-rise" || a == "-fall") {
                    inter_clock = true;
                } else if (!a.empty() && a.front() == '[') {
                    targets.push_back(a);
                } else if (!got_value) {
                    try {
                        size_t used = 0;
                        uncertainty = std::stod(a, &used);
                        if (used != a.size())
                            throw std::invalid_argument(a);
                    } catch (const std::logic_error &) {
                        log_error("set_clock_uncertainty: '%s' is not a number (on line %d)\n", a.c_str(), lineno);
                    }
                    const bool is_usable = std::isfinite(uncertainty) && uncertainty >= 0;
                    if (!is_usable)
                        log_error("set_clock_uncertainty: '%s' is not a number of 0 or more (on line %d)\n", a.c_str(),
                                  lineno);
                    // the timing analysis adds it to delays of a few ns
                    const bool is_in_range = uncertainty <= 1000.0;
                    if (!is_in_range)
                        log_error("set_clock_uncertainty: '%s' is more than 1000 ns (on line %d)\n", a.c_str(),
                                  lineno);
                    got_value = true;
                } else {
                    targets.push_back(a);
                }
            }
            if (inter_clock) {
                log_warning("ignoring set_clock_uncertainty with -from, -to, -rise or -fall: only the uncertainty of "
                            "one clock is read (on line %d)\n",
                            lineno);
                goto nextline;
            }
            if (!got_value)
                log_error("set_clock_uncertainty without a value (on line %d)\n", lineno);
            if (targets.empty())
                log_error("set_clock_uncertainty without a clock (on line %d)\n", lineno);
            if (!want_setup && !want_hold)
                want_setup = want_hold = true;
            std::vector<NetInfo *> clock_nets;
            for (const std::string &target : targets) {
                const bool is_get_clocks = target.rfind("[get_clocks", 0) == 0;
                if (is_get_clocks) {
                    XdcClockSet selected;
                    std::string unsupported;
                    const bool is_read = select_clocks(target, selected, unsupported);
                    if (!is_read) {
                        log_warning("ignoring set_clock_uncertainty on %s: %s (on line %d)\n", target.c_str(),
                                    unsupported.c_str(), lineno);
                        continue;
                    }
                    // [get_clocks] alone is every clock, the nets a create_clock has constrained
                    if (selected.complement) {
                        for (auto &net : ctx->nets)
                            if (net.second->clkconstr != nullptr)
                                clock_nets.push_back(net.second.get());
                    }
                    for (IdString name : selected.nets)
                        clock_nets.push_back(ctx->nets.at(name).get());
                } else {
                    std::vector<NetInfo *> found = get_nets(target);
                    if (found.empty())
                        log_warning("set_clock_uncertainty: target %s matched nothing (on line %d)\n", target.c_str(),
                                    lineno);
                    clock_nets.insert(clock_nets.end(), found.begin(), found.end());
                }
            }
            const int64_t picoseconds = std::llround(uncertainty * 1000.0);
            for (NetInfo *net : clock_nets) {
                if (want_setup)
                    net->attrs[ctx->id("NEXTPNR_CLK_UNCERTAINTY_SETUP")] = Property(picoseconds, 64);
                if (want_hold)
                    net->attrs[ctx->id("NEXTPNR_CLK_UNCERTAINTY_HOLD")] = Property(picoseconds, 64);
            }
        } else if (cmd == "set_clock_groups" || cmd == "set_false_path") {
            // set_clock_groups -asynchronous (or -physically_exclusive, -logically_exclusive) -group <clocks> ...:
            // no path between two groups is timed, either way; one group alone, against every other clock.
            // set_false_path -from <clocks> -to <clocks>: no path from the one to the other is timed; a side left out
            // is every clock. Applied before placement (apply_clock_exceptions). A form this reader does not take is
            // skipped whole, with a warning: its paths stay timed.
            const bool is_groups = cmd == "set_clock_groups";
            std::vector<XdcClockSet> groups;
            XdcClockSet from, to;
            bool has_from = false, has_to = false, has_kind = false, to_or_from_a_port = false;
            std::string unsupported;
            for (int c = 1; c < int(arguments.size()) && unsupported.empty(); c++) {
                const std::string &a = arguments.at(c);
                const bool has_value = c + 1 < int(arguments.size());
                const bool takes_no_value = a == "-quiet" || a == "-reset_path";
                const bool is_kind =
                        a == "-asynchronous" || a == "-physically_exclusive" || a == "-logically_exclusive";
                const bool is_group = is_groups && a == "-group" && has_value;
                const bool is_side = !is_groups && (a == "-from" || a == "-to") && has_value;
                const bool is_name = is_groups && a == "-name" && has_value;
                const bool is_group_kind = is_groups && is_kind;
                const bool is_taken = is_group || is_side;
                if (takes_no_value)
                    continue;
                if (is_group_kind) {
                    has_kind = true;
                    continue;
                }
                if (is_name) {
                    c++;
                    continue;
                }
                if (!is_taken) {
                    unsupported = "argument '" + a + "'";
                    break;
                }
                const std::string &sel = arguments.at(++c);
                // only clocks: the timing analysis has no path from or to a top-level port, and an exception on
                // cells, pins or nets would need one per path
                const bool is_command = sel.size() >= 2 && sel.front() == '[' && sel.back() == ']';
                const std::vector<std::string> words = tcl_words(is_command ? sel.substr(1, sel.size() - 2) : "");
                const std::string kind = words.empty() ? std::string() : words.front();
                const bool names_ports = kind == "get_ports";
                const bool side_is_a_port = is_side && names_ports;
                if (side_is_a_port) {
                    to_or_from_a_port = true;
                    continue;
                }
                XdcClockSet clocks;
                const bool is_selected = select_clocks(sel, clocks, unsupported);
                if (!is_selected)
                    break;
                const bool is_from = a == "-from";
                if (is_group) {
                    groups.push_back(clocks);
                } else if (is_from) {
                    from = clocks;
                    has_from = true;
                } else {
                    to = clocks;
                    has_to = true;
                }
            }
            const bool no_group = is_groups && groups.empty();
            const bool no_kind = is_groups && !has_kind;
            const bool no_side = !is_groups && !has_from && !has_to;
            const bool lacks_a_kind = unsupported.empty() && no_kind;
            if (lacks_a_kind)
                unsupported = "a set_clock_groups without -asynchronous, -physically_exclusive or "
                              "-logically_exclusive";
            const bool lacks_a_group = unsupported.empty() && no_group;
            if (lacks_a_group)
                unsupported = "a set_clock_groups without -group";
            const bool is_unsupported = !unsupported.empty();
            if (is_unsupported) {
                log_warning("ignoring %s with unsupported %s: these paths stay timed (on line %d)\n", cmd.c_str(),
                            unsupported.c_str(), lineno);
                goto nextline;
            }
            if (to_or_from_a_port) {
                log_info("%s to or from a port: the timing analysis times no path that starts or ends at a "
                         "top-level port, nothing to exclude (on line %d)\n",
                         cmd.c_str(), lineno);
                goto nextline;
            }
            if (no_side) {
                log_warning("ignoring set_false_path without -from or -to (on line %d)\n", lineno);
                goto nextline;
            }
            if (is_groups) {
                const bool one_group = groups.size() == 1;
                // [get_clocks] alone is every clock: no clock is left outside the group, and Vivado times every path
                const bool one_group_of_every_clock = one_group && groups.front().complement;
                if (one_group_of_every_clock) {
                    log_warning("ignoring set_clock_groups with one group of every clock: no other clock to exclude, "
                                "these paths stay timed (on line %d)\n",
                                lineno);
                    goto nextline;
                }
                if (one_group) {
                    // one group: asynchronous to every other clock
                    XdcClockSet others = groups.front();
                    others.complement = true;
                    groups.push_back(others);
                }
                for (size_t i = 0; i < groups.size(); i++)
                    for (size_t j = 0; j < groups.size(); j++) {
                        const bool two_groups = i != j;
                        if (two_groups)
                            xdc_false_clock_paths.push_back(
                                    XdcFalseClockPath{groups.at(i), groups.at(j), true, lineno});
                    }
            } else {
                // a side left out is every clock
                const bool from_every_clock = !has_from;
                if (from_every_clock)
                    from.complement = true;
                const bool to_every_clock = !has_to;
                if (to_every_clock)
                    to.complement = true;
                xdc_false_clock_paths.push_back(XdcFalseClockPath{from, to, false, lineno});
            }
        } else if (cmd == "set_multicycle_path") {
            // set_multicycle_path [-setup|-hold] [-end] <N> -to <sel>: the -to cells carry N (NEXTPNR_MCP_SETUP)
            // for the timing analysis. <sel> is a list of cell names, or [get_cells ...] with names or
            // -filter {NAME =~ <glob>} or {NAME == <name>}. get_pins and get_nets are not taken: the tag relaxes
            // every input of a cell, and Vivado does not apply a net in -to.
            //  (Port of nextpnr-xilinx 813bb715.)
            auto glob_match = [](const std::string &name, const std::string &pat) {
                // simple '*' wildcard match
                size_t n = 0, p = 0, star = std::string::npos, mark = 0;
                while (n < name.size()) {
                    bool pattern_remaining = p < pat.size();
                    bool pattern_char_matches = pattern_remaining && (pat[p] == name[n] || pat[p] == '?');
                    bool pattern_at_star = pattern_remaining && pat[p] == '*';
                    bool can_backtrack_to_star = star != std::string::npos;
                    if (pattern_char_matches) {
                        ++n;
                        ++p;
                    } else if (pattern_at_star) {
                        star = p++;
                        mark = n;
                    } else if (can_backtrack_to_star) {
                        p = star + 1;
                        n = ++mark;
                    } else
                        return false;
                }
                while (p < pat.size() && pat[p] == '*')
                    ++p;
                return p == pat.size();
            };
            // The cells a name or glob selects; an exact name (NAME ==) is never a glob
            auto add_matches = [&](const std::string &pattern, const bool is_exact, std::vector<CellInfo *> &cells) {
                const bool is_glob = !is_exact && pattern.find_first_of("*?") != std::string::npos;
                if (!is_glob) {
                    IdString name = ctx->id(pattern);
                    if (!ctx->cells.count(name) && !debus_zero(pattern).empty())
                        name = ctx->id(debus_zero(pattern));
                    if (ctx->cells.count(name))
                        cells.push_back(ctx->cells.at(name).get());
                    return;
                }
                for (auto &cell : ctx->cells) {
                    // the JSON frontend's constant drivers, e.g. "g[0].q.CE$const$VCC$12", are not paths
                    const bool is_constant_driver = cell.second->type.in(id_GND, id_VCC);
                    if (!is_constant_driver && glob_match(cell.first.str(ctx), pattern))
                        cells.push_back(cell.second.get());
                }
            };
            // The cells of a -to selector; false, with a warning, for a form this reader does not take
            auto select_cells = [&](const std::string &sel, std::vector<CellInfo *> &cells) {
                const bool is_command = sel.size() >= 2 && sel.front() == '[' && sel.back() == ']';
                std::vector<std::string> words =
                        tcl_words(is_command ? sel.substr(1, sel.size() - 2) : strip_quotes(sel));
                std::string kind = "get_cells";
                int cursor = 0;
                if (is_command) {
                    kind = words.empty() ? std::string() : words.front();
                    const bool is_supported_command = kind == "get_cells";
                    if (!is_supported_command) {
                        log_warning("ignoring set_multicycle_path with unsupported selector '%s' (on line %d)\n",
                                    sel.c_str(), lineno);
                        return false;
                    }
                    cursor = 1;
                }
                // -filter narrows the named objects, as in Vivado; without names it selects from all of them
                std::vector<CellInfo *> named, filtered;
                bool has_names = false, has_filter = false;
                for (; cursor < int(words.size()); cursor++) {
                    const std::string &w = words.at(cursor);
                    const bool names_are_flat = w == "-hier" || w == "-hierarchical" || w == "-quiet";
                    if (names_are_flat)
                        continue;
                    const bool is_filter = w == "-filter" && cursor + 1 < int(words.size());
                    if (is_filter) {
                        // only NAME =~ <glob> and NAME == <name>
                        std::vector<std::string> expr = tcl_words(strip_quotes(words.at(++cursor)));
                        const bool is_name_filter =
                                expr.size() == 3 && expr.at(0) == "NAME" && (expr.at(1) == "=~" || expr.at(1) == "==");
                        if (!is_name_filter) {
                            log_warning("ignoring set_multicycle_path with unsupported -filter '%s', only "
                                        "NAME =~ <glob> or NAME == <name> (on line %d)\n",
                                        words.at(cursor).c_str(), lineno);
                            return false;
                        }
                        // NAME == compares the whole name, as in Vivado: a '*' there is not a wildcard
                        const bool is_exact = expr.at(1) == "==";
                        add_matches(strip_quotes(expr.at(2)), is_exact, filtered);
                        has_filter = true;
                        continue;
                    }
                    const bool is_other_option = w.front() == '-';
                    if (is_other_option) {
                        log_warning("ignoring set_multicycle_path with unsupported %s option '%s' (on line %d)\n",
                                    kind.c_str(), w.c_str(), lineno);
                        return false;
                    }
                    for (const std::string &name : tcl_words(strip_quotes(w)))
                        add_matches(name, false, named);
                    has_names = true;
                }
                if (has_names && has_filter) {
                    pool<IdString> passes_filter;
                    for (CellInfo *cell : filtered)
                        passes_filter.insert(cell->name);
                    for (CellInfo *cell : named)
                        if (passes_filter.count(cell->name))
                            cells.push_back(cell);
                } else {
                    cells.insert(cells.end(), named.begin(), named.end());
                    cells.insert(cells.end(), filtered.begin(), filtered.end());
                }
                return true;
            };
            int cycles = 0;
            bool is_hold = false;
            std::string to_sel;
            for (int c = 1; c < int(arguments.size()); c++) {
                const std::string &a = arguments.at(c);
                const bool has_value = c + 1 < int(arguments.size());
                // an N that does not fit an int is not taken (Vivado refuses 2^32 and more)
                const bool is_cycle_count = !a.empty() && a.size() <= 10 &&
                                            std::all_of(a.begin(), a.end(), ::isdigit) &&
                                            std::strtoll(a.c_str(), nullptr, 10) <= std::numeric_limits<int>::max();
                // -end: the capture edge moves N-1 capture periods. -start counts launch periods, which the
                // timing hook does not know, so it is left to the unsupported-argument warning below.
                const bool has_no_effect_here = a == "-setup" || a == "-end";
                if (has_no_effect_here)
                    continue;
                if (a == "-hold")
                    is_hold = true;
                else if (a == "-from") {
                    log_warning("ignoring unsupported XDC option '-from' in set_multicycle_path (on line %d)\n", lineno);
                    goto nextline;
                } else if (a == "-to" && has_value)
                    to_sel = arguments.at(++c);
                else if (is_cycle_count)
                    cycles = std::stoi(a);
                else {
                    log_warning("ignoring set_multicycle_path with unsupported argument '%s' (on line %d)\n", a.c_str(),
                                lineno);
                    goto nextline;
                }
            }
            if (is_hold) {
                log_info("set_multicycle_path -hold: hold stays checked on the launch edge (on line %d)\n", lineno);
                goto nextline;
            }
            const bool is_incomplete = cycles < 1 || to_sel.empty();
            if (is_incomplete) {
                log_warning("ignoring set_multicycle_path without N of 1 or more, or without -to (on line %d)\n",
                            lineno);
                goto nextline;
            }
            std::vector<CellInfo *> to_cells;
            if (!select_cells(to_sel, to_cells))
                goto nextline;
            pool<IdString> tagged;
            for (CellInfo *cell : to_cells)
                if (tagged.insert(cell->name).second)
                    cell->attrs[id_NEXTPNR_MCP_SETUP] = std::to_string(cycles);
            if (tagged.empty())
                log_warning("set_multicycle_path: the -to list matches no cells (on line %d)\n", lineno);
            else
                log_info("set_multicycle_path: setup multicycle %d tagged on %d cells (on line %d)\n", cycles,
                         int(tagged.size()), lineno);
        } else {
            log_warning("ignoring unsupported XDC command '%s' (on line %d)\n", cmd.c_str(), lineno);
        }

    nextline:; // Phony statement to have something legal after the label
    }
    if (!isempty(linebuf)) {
        log_nonfatal_error("unexpected end of XDC file\n");
        num_errors++;
    }
    bool report_missing_targets = missing_targets > 0 && ctx->verbose;
    if (report_missing_targets)
        log_info("%d XDC constraint target(s) reference ports or nets that are not in this design and were "
                 "ignored (a board-level XDC normally constrains more pins than a design uses)\n",
                 missing_targets);
    if (num_errors > 0) {
        log_error("Stopping the program after %u errors found in XDC file\n", num_errors);
    }
}

// set_clock_groups and set_false_path between clocks, before placement (prePlace: after packing, and after
// assignArchInfo() has given each cell its timing class): each capture clock net gets, in its
// NEXTPNR_FALSE_PATH_FROM attribute, the launch clock nets whose paths to it are not timed (one per line); the timing
// analysis reads it (common/kernel/timing.cc). A clock is a net on the clock port of a register, as the timing
// analysis has it, and it carries the clock of its source: up through the buffers that pass a clock unchanged (the
// ones pack_clocking.cc copies a constraint through) to a port, a PLL or MMCM output, a dividing BUFR or logic.
void XilinxImpl::apply_clock_exceptions()
{
    const bool nothing_to_apply = xdc_false_clock_paths.empty();
    if (nothing_to_apply)
        return;

    std::vector<IdString> clocks;
    pool<IdString> known_clocks;
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        for (auto &port : ci->ports) {
            const bool is_connected = port.second.net != nullptr;
            if (!is_connected)
                continue;
            int count = 0;
            const TimingPortClass cls = ctx->getPortTimingClass(ci, port.first, count);
            const bool is_register_port = cls == TMG_REGISTER_INPUT || cls == TMG_REGISTER_OUTPUT;
            if (!is_register_port)
                continue;
            for (int i = 0; i < count; i++) {
                const NetInfo *clk = ci->getPort(ctx->getPortClockingInfo(ci, port.first, i).clock_port);
                const bool is_new_clock = clk != nullptr && known_clocks.insert(clk->name).second;
                if (is_new_clock)
                    clocks.push_back(clk->name);
            }
        }
    }

    auto unchanged_inputs = [&](const CellInfo *ci, IdString port) -> std::vector<IdString> {
        const bool is_bufgctrl = ci->type == id_BUFGCTRL && port == id_O;
        const bool is_buffer = ci->type.in(id_BUFHCE_BUFHCE, id_BUFIO_BUFIO, id_BUFMRCE) && port == id_O;
        const bool is_bufr = ci->type == id_BUFR_BUFR && port == id_O;
        const bool is_input_buffer = ci->type.in(id_IOB33M_INBUF_EN, id_IOB33S_INBUF_EN, id_IOB33_INBUF_EN,
                                                 id_IOB18_INBUF_DCIEN, id_IOB18M_INBUF_DCIEN) &&
                                     port == id_OUT;
        if (is_bufgctrl)
            return {id_I0, id_I1};
        if (is_buffer)
            return {id_I};
        if (is_bufr) {
            const bool divides = str_or_default(ci->params, ctx->id("BUFR_DIVIDE"), "BYPASS") != "BYPASS";
            if (divides)
                return {};
            return {id_I};
        }
        if (is_input_buffer)
            return {id_PAD};
        return {};
    };
    // the sources of the clocks a net carries (a BUFGCTRL with both inputs carries both clocks)
    dict<IdString, pool<IdString>> source_cache;
    std::function<pool<IdString>(IdString, int)> sources = [&](IdString name, int depth) -> pool<IdString> {
        auto cached = source_cache.find(name);
        const bool is_cached = cached != source_cache.end();
        if (is_cached)
            return cached->second;
        pool<IdString> found;
        const NetInfo *net = ctx->nets.count(name) ? ctx->nets.at(name).get() : nullptr;
        const CellInfo *driver = net != nullptr ? net->driver.cell : nullptr;
        const bool can_go_up = driver != nullptr && depth < 32;
        if (can_go_up) {
            for (IdString input : unchanged_inputs(driver, net->driver.port)) {
                const NetInfo *up = driver->getPort(input);
                const bool is_connected = up != nullptr;
                if (is_connected) {
                    for (IdString src : sources(up->name, depth + 1))
                        found.insert(src);
                }
            }
        }
        const bool is_source = found.empty();
        if (is_source)
            found.insert(name);
        source_cache[name] = found;
        return found;
    };

    // the sources of a set of clocks, with the clocks a PLL, an MMCM or a dividing BUFR makes from them if asked
    auto set_sources = [&](const XdcClockSet &set, int line) {
        pool<IdString> roots;
        for (IdString name : set.nets) {
            const bool still_there = ctx->nets.count(name) != 0;
            if (!still_there) {
                log_warning("XDC clock exceptions: net '%s' (on line %d) is gone after packing\n", name.c_str(ctx),
                            line);
                continue;
            }
            for (IdString src : sources(name, 0))
                roots.insert(src);
        }
        bool grew = set.with_generated;
        while (grew) {
            grew = false;
            for (auto &cell : ctx->cells) {
                CellInfo *ci = cell.second.get();
                const bool is_pll = ci->type.in(id_MMCME2_ADV_MMCME2_ADV, id_PLLE2_ADV_PLLE2_ADV);
                const bool is_bufr = ci->type == id_BUFR_BUFR;
                const bool makes_clocks = is_pll || is_bufr;
                if (!makes_clocks)
                    continue;
                bool from_these = false;
                for (IdString input : {id_CLKIN1, id_CLKIN2, id_I}) {
                    const NetInfo *in_net = ci->getPort(input);
                    const bool is_connected = in_net != nullptr;
                    if (is_connected) {
                        for (IdString src : sources(in_net->name, 0))
                            from_these = from_these || roots.count(src);
                    }
                }
                const bool not_from_these = !from_these;
                if (not_from_these)
                    continue;
                for (auto &port : ci->ports) {
                    const std::string port_name = port.first.str(ctx);
                    const bool is_clock_output =
                            port.second.type == PORT_OUT && port.second.net != nullptr &&
                            (is_bufr || port_name.rfind("CLKOUT", 0) == 0 || port_name.rfind("CLKFBOUT", 0) == 0);
                    if (is_clock_output) {
                        for (IdString src : sources(port.second.net->name, 0)) {
                            const bool is_new = roots.insert(src).second;
                            grew = grew || is_new;
                        }
                    }
                }
            }
        }
        return roots;
    };
    auto members = [&](const XdcClockSet &set, const pool<IdString> &roots) {
        std::vector<IdString> in_set;
        for (IdString clk : clocks) {
            bool shares_a_source = false;
            for (IdString src : sources(clk, 0))
                shares_a_source = shares_a_source || roots.count(src);
            const bool is_member = shares_a_source != set.complement;
            if (is_member)
                in_set.push_back(clk);
        }
        return in_set;
    };

    // Vivado times each pair of clocks on its own; a net here is timed or not as a whole. A net that carries two clocks
    // (a BUFGMUX) is left out against another only if each pair of their clocks is excluded: the pairs of sources the
    // exceptions exclude.
    pool<IdString> all_sources;
    for (IdString clk : clocks)
        for (IdString src : sources(clk, 0))
            all_sources.insert(src);
    std::vector<std::pair<pool<IdString>, pool<IdString>>> roots_of;
    pool<std::pair<IdString, IdString>> excluded_sources;
    for (const auto &fp : xdc_false_clock_paths) {
        roots_of.push_back(std::make_pair(set_sources(fp.from, fp.line), set_sources(fp.to, fp.line)));
        const auto &roots = roots_of.back();
        for (IdString launch : all_sources)
            for (IdString capture : all_sources) {
                const bool from_takes_it = (roots.first.count(launch) != 0) != fp.from.complement;
                const bool to_takes_it = (roots.second.count(capture) != 0) != fp.to.complement;
                const bool is_one_clock = launch == capture;
                const bool excludes = from_takes_it && to_takes_it && !(fp.between_groups && is_one_clock);
                if (excludes)
                    excluded_sources.insert(std::make_pair(launch, capture));
            }
    }
    auto each_pair_of_clocks_excluded = [&](IdString launch, IdString capture) {
        for (IdString a : sources(launch, 0))
            for (IdString b : sources(capture, 0)) {
                const bool is_timed = excluded_sources.count(std::make_pair(a, b)) == 0;
                if (is_timed)
                    return false;
            }
        return true;
    };

    dict<IdString, std::vector<IdString>> launches_of;
    std::vector<std::pair<std::pair<IdString, IdString>, std::vector<int>>> excluded;
    dict<std::pair<IdString, IdString>, int> excluded_index;
    pool<std::pair<IdString, IdString>> stays_timed;
    for (size_t k = 0; k < xdc_false_clock_paths.size(); k++) {
        const auto &fp = xdc_false_clock_paths.at(k);
        const std::vector<IdString> launches = members(fp.from, roots_of.at(k).first);
        const std::vector<IdString> captures = members(fp.to, roots_of.at(k).second);
        const bool matches_nothing = launches.empty() || captures.empty();
        if (matches_nothing)
            log_warning("XDC clock exceptions: the exception on line %d matches no %s clock of the design\n", fp.line,
                        launches.empty() ? "launch" : "capture");
        for (IdString launch : launches)
            for (IdString capture : captures) {
                const bool is_one_clock = launch == capture;
                const bool skip = fp.between_groups && is_one_clock;
                if (skip)
                    continue;
                auto key = std::make_pair(launch, capture);
                const bool partly_timed = !each_pair_of_clocks_excluded(launch, capture);
                if (partly_timed) {
                    const bool first_time = stays_timed.insert(key).second;
                    if (first_time)
                        log_info("XDC clock exceptions: %s -> %s stays timed: one of the clocks they carry is timed "
                                 "against the other (on line %d)\n",
                                 launch.c_str(ctx), capture.c_str(ctx), fp.line);
                    continue;
                }
                auto seen = excluded_index.find(key);
                const bool is_new_pair = seen == excluded_index.end();
                if (is_new_pair) {
                    excluded_index[key] = int(excluded.size());
                    excluded.push_back(std::make_pair(key, std::vector<int>{fp.line}));
                    launches_of[capture].push_back(launch);
                } else {
                    auto &lines = excluded.at(seen->second).second;
                    const bool new_line = std::find(lines.begin(), lines.end(), fp.line) == lines.end();
                    if (new_line)
                        lines.push_back(fp.line);
                }
            }
    }
    const bool nothing_excluded = excluded.empty();
    if (nothing_excluded)
        return;
    const IdString attr = ctx->id("NEXTPNR_FALSE_PATH_FROM");
    for (IdString capture : clocks) {
        auto found = launches_of.find(capture);
        const bool has_launches = found != launches_of.end();
        if (!has_launches)
            continue;
        std::string list;
        for (IdString launch : found->second)
            list += (list.empty() ? "" : "\n") + launch.str(ctx);
        ctx->nets.at(capture)->attrs[attr] = list;
    }
    log_info("XDC clock exceptions: %d pair(s) of clocks are not timed:\n", int(excluded.size()));
    for (auto &pair : excluded) {
        std::string lines;
        for (int l : pair.second)
            lines += (lines.empty() ? "" : ", ") + std::to_string(l);
        log_info("    %s -> %s (on line %s)\n", pair.first.first.c_str(ctx), pair.first.second.c_str(ctx),
                 lines.c_str());
    }
}

NEXTPNR_NAMESPACE_END
