/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef DEPTHTRON_NK_PARSER_H
#define DEPTHTRON_NK_PARSER_H

#include <iosfwd>
#include <map>
#include <string>
#include <vector>

namespace DepthtronNk {

using Knobs = std::map<std::string, std::string>;

struct Node
{
    std::string type;
    Knobs knobs;
    // Nuke input index order (for Merge, B then A). -1 means disconnected.
    std::vector<int> inputs;
    // Optional inputs usually carry masks. -1 means no optional inputs were declared.
    int firstOptionalInput = -1;
};

struct Script
{
    Knobs root;
    std::vector<Node> nodes;
    std::vector<std::string> warnings;
};

// Parses saved declarations only. Throws std::runtime_error for unusable files.
Script parse(std::istream& input);

} // namespace DepthtronNk

#endif // DEPTHTRON_NK_PARSER_H
