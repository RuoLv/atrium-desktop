// The control centre's optional modules in rows (controlRows), between the connections and the
// sliders. A row is four cells wide and laid out one of five ways, each of them full: one wide tile,
// two tiles, a tile and two round buttons (the tile on the left or the right), or four round buttons.
// The settings app fills its places; a module put in a round place is a round button (its symbol),
// in a tile's place a tile (its symbol, name and state). A row with places left empty closes up
// as it is drawn (one module: a wide tile; two: two tiles; three: a tile and two buttons), so the
// rows always end flush. Mirrored by the settings app's ControlRows.cs.
#pragma once

#include <string>
#include <vector>

namespace atrium {

// The modules, in the settings app's order: the system's switches, VPN and studio effects (their own pages), then the actions.
inline constexpr const wchar_t* kControlModules[] = {L"stage", L"energysaver", L"darkmode",   L"hotspot", L"dnd",          L"airplane",   L"hideicons",
                                                     L"vpn",   L"studio",      L"screenshot", L"record",  L"livecaptions", L"calculator", L"settings"};
inline constexpr size_t kControlRowsMax = 8;

enum class ModuleForm { Circle, Tile, Wide };

// "wide", "pair", "left", "right", "four": the forms of its places; empty when unknown.
std::vector<ModuleForm> ControlLayoutForms(const std::wstring& layout);

struct ControlRow {
    std::wstring layout;
    std::vector<std::wstring> slots; // a module id or empty, one per place
};

// "left:stage,darkmode," -> {left, {stage, darkmode, ""}}, as given (NormalizeControlRows checks it).
ControlRow ParseControlRow(const std::wstring& text);
std::wstring ControlRowText(const ControlRow& row);
// Known layouts only (at most kControlRowsMax rows), each with as many places as it has; a place
// holds a known module or nothing, each module once (night light, which was, is dark mode now).
void NormalizeControlRows(std::vector<std::wstring>& rows);
// The rows of the list the control centre had before (controlModules): two tiles a row, one
// left alone wide.
std::vector<std::wstring> ControlRowsFromModules(std::vector<std::wstring> modules);

// Where a module is drawn: its row (rows left empty skipped), its first cell and how many it takes.
struct ControlPlace {
    std::wstring id;
    ModuleForm form = ModuleForm::Tile;
    int row = 0, cell = 0, span = 2;
};
// The modules' places, the rows closed up; `rowCount` gets the rows drawn.
std::vector<ControlPlace> PlaceControlRows(const std::vector<std::wstring>& rows, int* rowCount = nullptr);

} // namespace atrium
