// Headless smoke test for the Symbols window (app/src/debug/symbols_ui.cpp, #1195): real ImGui frames over the mock core
// and the committed rln output.  Pins where the symbols come from, the search, and that a row's breakpoint lands on the
// processor its address belongs to.
#include "debug_mock.h"
#include "debug_session.h"
#include "debug_ui_fixture.h"
#include "symbols_ui.h"

#include "imgui.h"

#include <cstdio>
#include <string>

using namespace vj;

static int g_fail = 0, g_checks = 0;
#define CHECK(cond)                                                                \
    do {                                                                           \
        g_checks++;                                                                \
        if (!(cond)) {                                                             \
            g_fail++;                                                              \
            std::fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
        }                                                                          \
    } while (0)

static void acknowledgeTextures() {
    for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
        if (t->Status == ImTextureStatus_WantCreate) t->SetTexID((ImTextureID)1);
        if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) t->SetStatus(ImTextureStatus_OK);
        else if (t->Status == ImTextureStatus_WantDestroy) t->SetStatus(ImTextureStatus_Destroyed);
    }
}

static UiFixture* g_fx = nullptr;

static void frame(DebugSession& s) {
    ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
    ImGui::NewFrame();
    s.tick(0.0, false);
    drawSymbolsTool(s);
    ImGui::Render();
    acknowledgeTextures();
    g_fx->fill();
}

static bool contains(const std::string& haystack, const char* needle) { return haystack.find(needle) != std::string::npos; }

static size_t rowOf(const char* name) {
    for (size_t i = 0; i < symbols_test::rowCount(); i++)
        if (symbols_test::rowName(i) == name) return i;
    return (size_t)-1;
}

int main() {
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1100, 760);
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;

    UiFixture fx;
    g_fx = &fx;
    DebugSession& s = fx.s;
    const std::string dir = VJ_SYMBOL_FIXTURES;

    std::string content = dir + "/globals.cof";
    int reads = 0;
    SymbolsUiContext ctx;
    ctx.contentPath = [&content, &reads] {
        reads++;
        return content;
    };
    registerSymbolsTool(s, ctx);
    DebugTool* tool = s.findTool("symbols");
    CHECK(tool && tool->toggle);

    // 1. Closed, nothing is looked at.
    frame(s);
    CHECK(reads == 0);

    // 2. Open: the content's own table.
    tool->toggle();
    frame(s);
    CHECK(reads > 0);
    CHECK(symbols_test::rowCount() == 11);
    CHECK(contains(symbols_test::status(), "11 symbols from globals.cof"));

    // 3. The search narrows and clears, on names and on values; the default order is by value.
    CHECK(symbols_test::rowName(0) == "_start");
    symbols_test::setSearch("GPU_");
    frame(s);
    CHECK(symbols_test::rowCount() == 2);
    CHECK(symbols_test::rowName(0) == "gpu_blit");
    symbols_test::setSearch("$f03004");
    frame(s);
    CHECK(symbols_test::rowCount() == 1);
    CHECK(symbols_test::rowName(0) == "gpu_end");
    symbols_test::setSearch("no_such_symbol");
    frame(s);
    CHECK(symbols_test::rowCount() == 0);
    symbols_test::setSearch("");
    frame(s);
    CHECK(symbols_test::rowCount() == 11);

    // 4. A row's breakpoint goes to the processor that runs the address, and comes off again.
    symbols_test::toggleBreakpoint(s, rowOf("main_loop"));
    CHECK(s.hasBreakpoint(VJ_DBG_TARGET_M68K, 0x400A));
    CHECK(contains(symbols_test::status(), "Breakpoint set on main_loop"));
    symbols_test::toggleBreakpoint(s, rowOf("gpu_blit"));
    CHECK(s.hasBreakpoint(VJ_DBG_TARGET_GPU, 0xF03000));
    CHECK(!s.hasBreakpoint(VJ_DBG_TARGET_M68K, 0xF03000));
    frame(s);   // the rows draw with the boxes ticked
    symbols_test::toggleBreakpoint(s, rowOf("main_loop"));
    symbols_test::toggleBreakpoint(s, rowOf("gpu_blit"));
    CHECK(s.breakpoints().empty());
    CHECK(contains(symbols_test::status(), "Breakpoint removed from gpu_blit"));

    // 5. Another game: the table follows.  A linked-without-symbols file says what to do about it.
    content = dir + "/stripped.cof";
    frame(s);
    CHECK(symbols_test::rowCount() == 0);
    CHECK(contains(symbols_test::status(), "rln -s"));
    CHECK(!symbols_test::statusIsError());

    // 6. Content with no symbols of its own and nothing beside it, then a cartridge image with a .cof of the same name.
    content = dir + "/README.md";
    frame(s);
    CHECK(symbols_test::rowCount() == 0);
    CHECK(contains(symbols_test::status(), "carries no symbols"));
    content = dir + "/locals.j64";   // no such file: locals.cof beside it answers
    frame(s);
    CHECK(symbols_test::rowCount() == 12);
    CHECK(contains(symbols_test::status(), "12 symbols from locals.cof"));

    // 7. A picked file wins until the content changes; a bad one says so.
    symbolsToolFilePicked(dir + "/symbols.abs", symbolsToolTicket());
    frame(s);
    CHECK(symbols_test::rowCount() == 10);
    CHECK(contains(symbols_test::status(), "10 symbols from symbols.abs"));
    symbolsToolFilePicked(dir + "/symbols.s", symbolsToolTicket());
    frame(s);
    CHECK(symbols_test::rowCount() == 0);
    CHECK(symbols_test::statusIsError());
    content = dir + "/globals.cof";
    frame(s);
    CHECK(symbols_test::rowCount() == 11);

    // 8. Switching the tools off closes the window and drops the table.
    s.closeAllTools("hardcore");
    CHECK(!(tool->isOpen && tool->isOpen()));
    frame(s);
    CHECK(symbols_test::rowCount() == 0);

    // 9. Qodo: a file picked for that game is not loaded for the next one.  Picked but not drawn yet when the tools
    //    were switched off, or picked in a dialog opened before that: either is dropped.
    {
        const std::string prn = std::string(VJ_LISTING_FIXTURES) + "/game.prn";
        const std::string abs = dir + "/symbols.abs";
        content = dir + "/globals.cof";
        tool->toggle();
        frame(s);
        CHECK(symbols_test::rowCount() == 11 && s.listing().pickedPath().empty());
        const uintptr_t before = symbolsToolTicket();
        symbolsToolListingPicked(prn, before);   // waiting for the next draw...
        symbolsToolFilePicked(abs, before);
        s.closeAllTools("hardcore");             // ...when another game comes in
        content = dir + "/locals.j64";
        tool->toggle();
        frame(s);
        CHECK(s.listing().pickedPath().empty() && !contains(symbols_test::listingStatus(), "game.prn"));
        CHECK(symbols_test::rowCount() == 12 && contains(symbols_test::status(), "locals.cof"));
        symbolsToolListingPicked(prn, before);   // a dialog opened for the old game answers late
        symbolsToolFilePicked(abs, before);
        frame(s);
        CHECK(s.listing().pickedPath().empty() && !contains(symbols_test::listingStatus(), "game.prn"));
        CHECK(symbols_test::rowCount() == 12);
        symbolsToolListingPicked(prn, symbolsToolTicket());   // one opened for this game loads
        symbolsToolFilePicked(abs, symbolsToolTicket());
        frame(s);
        CHECK(s.listing().pickedPath() == prn && contains(symbols_test::listingStatus(), "game.prn"));
        CHECK(symbols_test::rowCount() == 10);
        s.closeAllTools("hardcore");
        frame(s);
    }

    // 10. Qodo: a dialog that answers after the window was closed by hand still reaches the CPU debugger, which reads
    //     the session's listing and symbols with this window shut.
    {
        const std::string prn = std::string(VJ_LISTING_FIXTURES) + "/game.prn";
        const std::string abs = dir + "/symbols.abs";
        content = dir + "/globals.cof";
        tool->toggle();
        frame(s);
        const uintptr_t ticket = symbolsToolTicket();   // the dialogs open...
        tool->toggle();                                  // ...the window is closed...
        CHECK(!(tool->isOpen && tool->isOpen()));
        frame(s);
        symbolsToolListingPicked(prn, ticket);           // ...and then they answer
        symbolsToolFilePicked(abs, ticket);
        frame(s);
        CHECK(s.listing().pickedPath() == prn);
        s.listing().ensure();
        CHECK(s.listing().sourcePath() == prn);
        s.symbols().ensure();
        CHECK(s.symbols().sourcePath() == abs);
        s.closeAllTools("hardcore");
        frame(s);
    }

    ImGui::DestroyContext();
    std::printf("debug_symbols_ui_smoke: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
