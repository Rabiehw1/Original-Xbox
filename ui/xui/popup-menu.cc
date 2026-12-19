//
// coppermine User Interface
//
// Copyright (C) 2020-2022 Matt Borgerson
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.
//
#include "ui/coppermine-notifications.h"
#include <algorithm>
#include <string>
#include <vector>
#include <filesystem>
#include <map>
#include "misc.hh"
#include "launcher.hh"
#include "actions.hh"
#include "font-manager.hh"
#include "viewport-manager.hh"
#include "scene-manager.hh"
#include "popup-menu.hh"
#include "input-manager.hh"
#include "coppermine-hud.h"
#include "IconsFontAwesome6.h"
#include "../coppermine-snapshots.h"
#include "main-menu.hh"

#include "gl-helpers.hh"
#include "debug.hh"
#include "monitor.hh"
#include "compat.hh"
#include "update.hh"
#include <functional>
#include <utility>

namespace {
using Panel = MainMenuScene::Panel;
using Action = std::function<void()>;
constexpr ImU32 white = IM_COL32(244,247,255,255);
constexpr ImU32 dim = IM_COL32(181,195,202,255);
constexpr ImU32 green = IM_COL32(96,246,174,255);
constexpr ImU32 copper = IM_COL32(248,174,110,255);
constexpr ImU32 edge = IM_COL32(201,235,224,39);
constexpr ImU32 surface = IM_COL32(16,27,27,255);

struct Canvas {
    ImDrawList *dl;
    float scale;
    bool mouse;
    ImVec2 pt(float x, float y) const { return ImVec2(x*scale, y*scale); }
    bool hit(float x, float y, float w, float h) const {
        return mouse && ImGui::IsMouseHoveringRect(pt(x,y), pt(x+w,y+h), false);
    }
    void box(float x, float y, float w, float h, ImU32 color, float radius=0, float stroke=0) {
        if (stroke) dl->AddRect(pt(x,y), pt(x+w,y+h), color, radius*scale, 0, stroke*scale);
        else dl->AddRectFilled(pt(x,y), pt(x+w,y+h), color, radius*scale);
    }
    void card(float x, float y, float w, float h) {
        box(x,y+8,w,h,IM_COL32(0,0,0,60),26);
        box(x,y,w,h,surface,26);
        box(x,y,w,h,edge,26,1);
    }
    void focus(float x, float y, float w, float h) {
        box(x,y,w,h,IM_COL32(30,66,53,255),14);
        box(x,y,w,h,green,14,2);
    }
    void text(float x, float y, float w, float size, ImU32 color, const std::string &s,
              float align=0, bool icon=false) {
        ImFont *font = icon ? g_font_mgr.m_menu_font : g_font_mgr.m_default_font;
        float width = font->CalcTextSizeA(size, FLT_MAX, 0, s.c_str()).x;
        if (width>w) {
            size *= std::max(.75f,w/width);
            width = font->CalcTextSizeA(size, FLT_MAX, 0, s.c_str()).x;
        }
        dl->PushClipRect(pt(x,y-size),pt(x+w,y+size),true);
        dl->AddText(font,size*scale,pt(x+std::max(0.f,w-width)*align,y-size*.5f),color,s.c_str());
        dl->PopClipRect();
    }
    void icon(float x, float y, ImU32 color, const char *glyph) {
        text(x,y,40,34,color,glyph,.5f,true);
    }
    void background(float w, float h) {
        box(0,0,w,h,IM_COL32(4,13,12,218));
        const ImU32 trace = IM_COL32(96,246,174,45);
        for (int i=0; i<h/26+3; ++i) {
            float y=i*26.f, a=w*(.08f+(i%7)*.048f), b=w*(.8f-(i%5)*.052f);
            ImVec2 points[] = {pt(0,y),pt(a,y),pt(a+50,y-50),pt(b,y-50),pt(b+55,y+5),pt(w,y+5)};
            dl->AddPolyline(points,6,trace,0,1.5f*scale);
            dl->AddCircle(points[3],4*scale,trace,12,1.5f*scale);
        }
    }
};

bool pressed(ImGuiKey key) { return ImGui::IsKeyPressed(key,false); }

enum class Screen { Root, Settings, Native, Disc, Games, Restart };
struct Row {
    std::string group, name, value, help;
    const char *icon;
    std::function<void(int)> change;
    bool toggle = false;
};
struct Cursor {
    int row = 0;
    float scroll = 0;
};

struct GameMenu {
    Screen screen = Screen::Root;
    Panel page = Panel::General;
    bool focus = false, quit = false, restart = false, closing = false;
    int root = 0, tab = 0;
    Cursor tabs[5], disc, games;
    std::multimap<std::string,std::string> library;
    std::vector<Row> rows;
    std::string heading;

    void leave_native() {
        if (screen == Screen::Native) g_main_menu.PanelView(page).Hide();
    }
    void native(Panel next) {
        leave_native();
        page = next;
        screen = Screen::Native;
        focus = true;
    }
    void back() {
        leave_native();
        switch (screen) {
        case Screen::Root: closing = true; break;
        case Screen::Settings: screen = Screen::Root; break;
        case Screen::Native: screen = root == 2 ? Screen::Root : Screen::Settings; break;
        case Screen::Games: screen = Screen::Disc; break;
        default: screen = Screen::Settings; break;
        }
    }
    void select(int i) {
        leave_native();
        screen = Screen::Root;
        root = i;
        switch (root) {
        case 0: closing = true; break;
        case 1: ActionSaveSnapshot(); closing = true; break;
        case 2: native(Panel::Snapshots); break;
        case 3: screen = Screen::Settings; break;
        case 4: quit = closing = true; break;
        }
    }

    void button(const char *name, const char *icon, Action action, const char *help="") {
        rows.push_back({heading,name,">",help,icon,[action](int dir){if (!dir) action();}});
    }
    void view(const char *name, const char *icon, Panel next) {
        button(name,icon,[this,next]{ native(next); });
    }
    void toggle(const char *name, bool &setting, const char *help="", const char *icon=ICON_FA_GEARS) {
        rows.push_back({heading,name,setting ? "On" : "Off",help,icon,
                        [&setting](int){ setting = !setting; },true});
    }
    template<typename T>
    void choice(const char *name, T &value, std::initializer_list<const char *> labels,
                const char *icon=ICON_FA_SLIDERS, const char *help="") {
        int n = int(labels.size());
        int i = std::clamp(int(value),0,n-1);
        rows.push_back({heading,name,labels.begin()[i],help,icon,
                        [&value,i,n](int dir){value=T((i+n+(dir<0 ? -1 : 1))%n);}});
    }
    void open_games() {
        library.clear();
        games = {};
        screen = Screen::Games;
        const char *dir = g_config.general.games_dir;
        if (!dir || !*dir) return;
        std::error_code ec;
        std::filesystem::directory_iterator it(std::filesystem::u8path(dir),ec), end;
        for (; !ec && it!=end; it.increment(ec)) {
            const auto &p = it->path();
            auto ext = p.extension().string();
            if (it->is_regular_file(ec) && (ext==".iso" || ext==".xiso" || ext==".chd"))
                library.emplace(p.stem().string(),p.string());
        }
    }
    void populate() {
        rows.clear();
        if (screen == Screen::Disc) {
            heading = "DVD DRIVE";
            button("Load disc image",ICON_FA_COMPACT_DISC, [this]{ ActionLoadDisc(); closing=true; });
            button("Eject disc",ICON_FA_EJECT, [this]{ ActionEjectDisc(); closing=true; });
            button("Games",ICON_FA_GAMEPAD,[this]{open_games();});
            return;
        }
        if (screen == Screen::Games) {
            heading = "GAMES";
            for (const auto &game : library)
                button(game.first.c_str(),ICON_FA_COMPACT_DISC,[this,path=game.second]{
                    g_launcher.Close();
                    ActionLaunchGame(path.c_str());
                    closing=true;
                });
            if (library.empty())
                button("No games found",ICON_FA_FOLDER,[this]{screen=Screen::Disc;},
                       "Set the games directory in General preferences.");
            return;
        }
        auto &d = g_config.display;
        auto &a = g_config.audio;
        switch (tab) {
        case 0:
            heading = "GAME SESSION";
            button("Screenshot",ICON_FA_CAMERA,[this]{ActionScreenshot();closing=true;},
                   "Capture the game without the overlay.");
            button("Change disc",ICON_FA_COMPACT_DISC,[this]{disc={}; screen=Screen::Disc;});
            button("Restart game",ICON_FA_ARROWS_ROTATE,[this]{restart=false; screen=Screen::Restart;});
            heading = "SAVES & STORAGE";
            view("Manage saves",ICON_FA_FLOPPY_DISK,Panel::Saves);
            view("Snapshots & shortcuts",ICON_FA_CLOCK_ROTATE_LEFT,Panel::Snapshots);
            heading = "PREFERENCES";
            view("General preferences",ICON_FA_SLIDERS,Panel::General);
            toggle("Show launcher on startup",g_config.general.launcher.show_on_start,"Standalone launches only.");
            toggle("Show welcome on startup",g_config.general.show_welcome,"Standalone launches only.");
            button("Exit Coppermine",ICON_FA_POWER_OFF,[this]{ ActionShutdown(); closing=true; });
            break;
        case 1: {
            heading = "DISPLAY";
            choice("Graphics renderer",d.renderer,{"Null","OpenGL",
#ifdef CONFIG_VULKAN
                   "Vulkan"
#endif
                   },ICON_FA_MICROCHIP,"Applies on restart.");
            const int scale = int(nv2a_get_surface_scale_factor());
            rows.push_back({heading,"Internal resolution",std::to_string(scale)+"x",
                "GPU surface scaling from 1x to 10x.", ICON_FA_EXPAND,
                [scale](int dir){nv2a_set_surface_scale_factor(std::clamp(scale+(dir<0?-1:1),1,10));}});
            toggle("Vertical refresh sync",d.window.vsync,"Synchronize with the display refresh.",ICON_FA_ARROWS_ROTATE);
            heading = "IMAGE QUALITY";
            choice("Texture filtering",d.filtering,{"Linear","Nearest"});
            choice("Aspect ratio",d.ui.aspect_ratio,{"Native","Auto","4 : 3","16 : 9"},ICON_FA_TV);
            toggle("Cache shaders to disk",g_config.perf.cache_shaders,"Reuse compiled shaders.",ICON_FA_FLOPPY_DISK);
            heading = "WINDOW & INTERFACE";
            rows.push_back({heading,"Fullscreen",coppermine_is_fullscreen()?"On":"Off","",ICON_FA_EXPAND,
                            [](int){coppermine_toggle_fullscreen();},true});
            choice("Display mode",d.ui.fit,{"Center","Scale","Stretch"});
            view("Display & interface options",ICON_FA_TV,Panel::Display);
            toggle("Set up NVIDIA profile",d.setup_nvidia_profile,"Applies on restart.");
            heading = "VULKAN DIAGNOSTICS";
            toggle("Validation layers",d.vulkan.validation_layers,"Requires Vulkan validation support. Restart to apply.");
            toggle("Debug shaders",d.vulkan.debug_shaders,"Applies on restart.");
            toggle("Assert on validation error",d.vulkan.assert_on_validation_msg,"Debugging only. May stop emulation.");
            break;
        }
        case 2: {
            heading = "OUTPUT";
            int level = int(a.volume_limit*100+.5f);
            rows.push_back({heading,"Volume limit",std::to_string(level)+"%","Left / right adjusts the output level.",
                ICON_FA_VOLUME_HIGH,[level](int dir){
                    g_config.audio.volume_limit=std::clamp(level+(dir<0?-5:5),0,100)/100.f;
                }});
            heading = "XBOX AUDIO";
            toggle("Real-time DSP processing",a.use_dsp,"Experimental audio accuracy.");
            toggle("DSP JIT engine",a.use_dsp_jit);
            toggle("HRTF filtering",a.hrtf,"Spatial filtering for 3D voices.");
            rows.push_back({heading,"Voice processing workers",a.vp.num_workers ? std::to_string(a.vp.num_workers) : "Auto",
                "Applies on restart. Auto uses the available CPU cores.",ICON_FA_MICROCHIP,[](int dir){
                    auto &n = g_config.audio.vp.num_workers;
                    n=std::clamp(int(n)+(dir<0?-1:1),0,MAX_VOICE_WORKERS);
                }});
            view("Audio controls",ICON_FA_VOLUME_HIGH,Panel::Audio);
            break;
        }
        case 3:
            heading = "CONTROLLERS";
            view("Ports, bindings & accessories",ICON_FA_GAMEPAD,Panel::Input);
            toggle("Auto-bind controllers",g_config.input.auto_bind);
            toggle("Background input capture",g_config.input.background_input_capture,"Applies on restart.");
            break;
        case 4:
            heading = "XBOX HARDWARE";
            view("System memory, AV pack & files",ICON_FA_MICROCHIP,Panel::System);
            view("Network",ICON_FA_NETWORK_WIRED,Panel::Network);
            toggle("Fast disc loading",g_config.sys.fast_disc_loading,"Disable for original DVD timing.");
            heading = "DIAGNOSTICS";
            toggle("Record GPU commands",g_config.general.detailed_gpu_trace,"Restart required. Configured uploads include the trace.");
            toggle("Trace Obi-Wan loading loop",g_config.general.trace_obi_wan_operands,"Restart required. Slows emulation.");
            button("Monitor",ICON_FA_TV,[this]{monitor_window.is_open=true;closing=true;});
            button("Audio debugger",ICON_FA_VOLUME_HIGH,[this]{apu_window.m_is_open=true;closing=true;});
            button("Video debugger",ICON_FA_TV,[this]{video_window.m_is_open=true;closing=true;});
            heading = "INFORMATION";
#if defined(_WIN32)
            button("Check for updates",ICON_FA_ARROWS_ROTATE,[this]{update_window.is_open=true;closing=true;});
#endif
            if (COPPERMINE_COMPAT_REPORTS_ENABLED)
                button("Report compatibility",ICON_FA_GAMEPAD,[this]{compatibility_reporter_window.is_open=true;closing=true;});
            view("About Coppermine",ICON_FA_CIRCLE_INFO,Panel::About);
            break;
        }
    }

    int draw_root(Canvas &c, float x, float y, float h) {
        c.card(x,y,438,h);
        const float hero = h-438;
        if (g_menu_tex && hero>=160) {
            const float w=std::min(630.f,hero*1.82f);
            c.dl->PushClipRect(c.pt(x+2,y+2),c.pt(x+436,y+hero),true);
            c.dl->AddImageRounded((ImTextureID)(intptr_t)g_menu_tex,
                                  c.pt(x+219-w/2,y+2),c.pt(x+219+w/2,y+2+w*.5625f),
                                  {0,0},{1,1},IM_COL32_WHITE,24*c.scale);
            c.dl->AddRectFilledMultiColor(c.pt(x+2,y+hero*.89f),c.pt(x+436,y+hero),
                                           0,0,surface,surface);
            c.dl->PopClipRect();
        } else {
            c.text(x,y+hero*.4f,438,36,copper,"COPPERMINE",.5f);
            c.text(x,y+hero*.75f,438,20,green,"XBOX",.5f);
        }
        const char *names[] = {"Resume game","Save state","Load state","Settings",
            coppermine_has_command_line_disc() ? "Return to library" : "Quit Coppermine"};
        const char *icons[] = {ICON_FA_CIRCLE_PLAY,ICON_FA_FLOPPY_DISK,ICON_FA_CLOCK_ROTATE_LEFT,
                               ICON_FA_GEARS,ICON_FA_ARROW_LEFT};
        for (int i=0;i<5;++i) {
            float top=y+hero+4+74*i+(i==4?24:0);
            if (i==4) c.box(x+24,top-15,390,1,edge);
            if (root==i) c.focus(x+24,top,390,70);
            c.icon(x+41,top+35,root==i ? green : dim,icons[i]);
            c.text(x+94,top+35,270,24,white,names[i]);
            if (i==3) c.text(x+370,top+35,35,24,green,">");
            if (c.hit(x+24,top,390,70)) return i;
        }
        return -1;
    }

    void draw_native(Canvas &c, float x, float y, float w, float h) {
        ImGui::SetCursorScreenPos(c.pt(x,y));
        ImGui::PushID(int(page));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, surface);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(33,52,51,255));
        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(36,65,56,255));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(43,97,77,255));
        ImGui::PushStyleColor(ImGuiCol_CheckMark, green);
        ImGui::PushStyleColor(ImGuiCol_Header, IM_COL32(40,81,66,255));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(49,97,80,255));
        ImGui::PushStyleColor(ImGuiCol_Text,white);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,c.pt(12,12));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,7*c.scale);
        if (ImGui::BeginChild("##native",c.pt(w,h),ImGuiChildFlags_None,
                              ImGuiWindowFlags_HorizontalScrollbar)) {
            if (focus) {
                ImGui::SetWindowFocus();
                ImGui::SetKeyboardFocusHere();
                focus=false;
            }
            ImGui::PushFont(g_font_mgr.m_default_font);
            g_main_menu.PanelView(page).Draw();
            ImGui::PopFont();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(8);
        ImGui::PopID();
    }

    void draw_rows(Canvas &c, float x, float top, float w, float h, int dy, int dx, bool accept) {
        populate();
        Cursor &cursor = screen==Screen::Disc ? disc : screen==Screen::Games ? games : tabs[tab];
        int &selected = cursor.row;
        float &scroll = cursor.scroll;
        const int count = int(rows.size());
        if (!count) return;
        const float wheel = ImGui::GetIO().MouseWheel;
        if (wheel) dy = wheel>0 ? -1 : 1;
        selected=std::clamp(selected+dy,0,count-1);
        auto group = [&](int i){return !i || rows[i].group!=rows[i-1].group;};
        float total=0;
        for (int i=0;i<count;++i) {
            float start=total;
            if (group(i)) total+=44;
            total+=62;
            if (i==selected) scroll=std::max(total-h,std::min(scroll,start));
        }
        scroll=std::clamp(scroll,0.f,std::max(0.f,total-h));
        if (total>h) c.box(x+w+13,top+scroll*h/total,5,h*h/total,IM_COL32(138,174,163,165),3);
        float y=top-scroll;
        c.dl->PushClipRect(c.pt(x-2,top),c.pt(x+w+2,top+h),true);
        for (int i=0;i<count;++i) {
            auto &r=rows[i];
            if (group(i)) {
                c.text(x+4,y+22,w-8,18,copper,r.group);
                y+=44;
            }
            if (y<top+h && y+62>top) {
                if (c.hit(x,y,w,60) && c.hit(x,top,w,h)) {
                    selected=i;
                    accept=true;
                    if (!r.toggle && r.value!=">" && c.hit(x+w*.64f,y,45,60)) dx=-1;
                }
                if (selected==i) c.focus(x,y+1,w,59);
                else c.box(x,y+1,w,59,IM_COL32(255,255,255,10),10);
                c.icon(x+12,y+30,dim,r.icon);
                c.text(x+62,y+30,r.value==">" ? w-122 : w*.64f-69,22,white,r.name);
                if (r.toggle) {
                    bool on = r.value=="On";
                    c.text(x+w-178,y+30,80,20,dim,r.value,1);
                    c.box(x+w-78,y+16,54,28,on?green:IM_COL32(90,103,122,255),14);
                    c.dl->AddCircleFilled(c.pt(x+w-(on?39:63),y+30),10*c.scale,on?surface:white);
                } else {
                    if (r.value!=">") {
                        c.text(x+w*.64f,y+30,45,22,green,"<",.5f);
                        c.text(x+w*.64f+45,y+30,w*.36f-99,21,white,r.value,.5f);
                    }
                    c.text(x+w-51,y+30,32,22,green,">",.5f);
                }
            }
            y+=62;
        }
        c.dl->PopClipRect();
        c.text(x,top+h+29,w,18,dim,rows[selected].help);
        if (accept || dx) rows[selected].change(dx);
    }

    void draw_panel(Canvas &c,float x,float y,float w,float h,int dy,int dx,bool accept) {
        c.card(x,y,w,h);
        bool settings = screen==Screen::Settings;
        const char *title = settings ? "Settings" : screen==Screen::Disc ? "Change disc" :
            screen==Screen::Games ? "Games" : screen==Screen::Restart ? "Restart game" :
            root==2 ? "Load state" : "Settings";
        const ImU32 accent[] = {IM_COL32(155,89,49,255),copper,green,IM_COL32(170,102,60,255)};
        for (int i=0;i<4;++i) c.box(x+35+i*41,y,41,3,accent[i]);
        c.icon(x+37,y+54,green,settings ? ICON_FA_GEARS : ICON_FA_ARROW_LEFT);
        c.text(x+96,y+54,w-184,39,white,title);
        c.dl->AddCircle(c.pt(x+w-51,y+54),23*c.scale,edge,32,2*c.scale);
        c.icon(x+w-71,y+54,white,ICON_FA_XMARK);
        if (c.hit(x+w-78,y+26,54,56)) { closing=true; return; }
        if (!settings && c.hit(x+20,y+20,68,68)) { back();return; }
        if (settings) {
            const char *names[]={"General","Video","Audio","Controllers","Xbox"};
            const char *icons[]={ICON_FA_SLIDERS,ICON_FA_TV,ICON_FA_VOLUME_HIGH,ICON_FA_GAMEPAD,ICON_FA_MICROCHIP};
            const float tw=(w-44)/5;
            c.box(x,y+105,w,72,IM_COL32(0,0,0,34));
            for (int i=0;i<5;++i) {
                float tx=x+22+tw*i;
                if (c.hit(tx,y+105,tw,72)) tab=i;
                if (tab==i) {
                    c.box(tx+5,y+105,tw-10,72,IM_COL32(96,246,174,16));
                    c.box(tx+5,y+174,tw-10,3,green);
                }
                int pad = tw>154 ? 40 : 0;
                if (pad) c.icon(tx+2,y+140,i==tab ? green : dim,icons[i]);
                c.text(tx+pad,y+140,tw-pad-2,20,i==tab ? green : dim,names[i],.5f);
            }
        }
        const float top=y+(settings?184:108);
        if (screen==Screen::Native) {
            draw_native(c,x+26,top,w-52,y+h-82-top);
        } else if (screen==Screen::Restart) {
            if (dx) restart=dx>0;
            c.text(x+24,y+h/2-60,w-48,25,white,"Restart and lose unsaved progress?",.5f);
            for (int i=0;i<2;++i) {
                float bw=(w-160)/2, bx=x+70+i*(bw+20);
                if (restart==bool(i)) c.focus(bx,y+h/2,bw,70);
                c.text(bx,y+h/2+35,bw,23,white,i?"Restart":"Cancel",.5f);
                if (c.hit(bx,y+h/2,bw,70)) {restart=bool(i);accept=true;}
            }
            if (accept) {
                if (restart) {ActionReset();closing=true;}
                else back();
            }
        } else {
            draw_rows(c,x+32,top,w-64,y+h-133-top,dy,dx,accept);
        }
        c.box(x,y+h-72,w,1,edge);
        c.text(x+32,y+h-36,w-64,20,green,
               settings ? "LB / RB   Tabs        D-pad   Navigate        A   Select        B   Back" :
                          "D-pad   Navigate        A   Select        B   Back",.5f);
    }
};
GameMenu menu;
} // namespace

void PopupMenuScene::Show()
{
    back = loaded = menu.closing = menu.quit = false;
    menu.screen = Screen::Root;
    menu.root = 0;
    resume = runstate_is_running();
    if (resume) vm_stop(RUN_STATE_PAUSED);
}

void PopupMenuScene::Hide()
{
    menu.leave_native();
    if (menu.quit) {
        if (coppermine_has_command_line_disc()) ActionQuitToLauncher();
        else ActionShutdown();
    } else if (resume && (runstate_check(RUN_STATE_PAUSED) || runstate_check(RUN_STATE_RESTORE_VM))) {
        vm_start();
    }
    resume = false;
}

bool PopupMenuScene::Draw()
{
    if (loaded) { Hide(); return false; }
    ImGuiIO &io = ImGui::GetIO();
    const bool modal = ImGui::IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopup);
    const bool capture = g_main_menu.IsInputRebinding() || modal || io.WantTextInput;
    const bool cancel = !capture && (back || pressed(ImGuiKey_Escape) || pressed(ImGuiKey_GamepadFaceRight));
    back = false;
    if (cancel) menu.back();
    if (menu.closing) { Hide(); return false; }

    bool accept = !capture && !cancel && (pressed(ImGuiKey_Enter) || pressed(ImGuiKey_GamepadFaceDown));
    auto direction = [](ImGuiKey key, ImGuiKey pad, ImGuiKey stick) {
        return pressed(key) || pressed(pad) || pressed(stick);
    };
    int dy = direction(ImGuiKey_DownArrow,ImGuiKey_GamepadDpadDown,ImGuiKey_GamepadLStickDown) -
             direction(ImGuiKey_UpArrow,ImGuiKey_GamepadDpadUp,ImGuiKey_GamepadLStickUp);
    int dx = direction(ImGuiKey_RightArrow,ImGuiKey_GamepadDpadRight,ImGuiKey_GamepadLStickRight) -
             direction(ImGuiKey_LeftArrow,ImGuiKey_GamepadDpadLeft,ImGuiKey_GamepadLStickLeft);
    if (capture || cancel) dx=dy=0;
    if (!capture && menu.screen==Screen::Settings) {
        if (pressed(ImGuiKey_GamepadL1) || pressed(ImGuiKey_PageUp)) menu.tab=(menu.tab+4)%5;
        if (pressed(ImGuiKey_GamepadR1) || pressed(ImGuiKey_PageDown)) menu.tab=(menu.tab+1)%5;
    }

    ImGui::SetNextWindowPos({0,0});
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,ImVec2(0,0));
    ImGui::Begin("###CoppermineGame",nullptr,ImGuiWindowFlags_NoDecoration|ImGuiWindowFlags_NoBackground|
                 ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    const float fit=std::min(io.DisplaySize.x/590.f,io.DisplaySize.y/600.f);
    float scale=std::max(.01f,std::min(fit,std::max({.8f,io.DisplaySize.y/960.f,g_viewport_mgr.m_scale*.82f})));
    Canvas c{ImGui::GetWindowDrawList(),scale,!capture && ImGui::IsMouseClicked(ImGuiMouseButton_Left)};
    const float w=io.DisplaySize.x/scale,h=io.DisplaySize.y/scale;
    c.background(w,h);
    bool root=menu.screen==Screen::Root;
    bool split=!root && w>=1470;
    float height=std::min(792.f,h-32), width=std::min(966.f,w-32);
    float left=(w-(split?1438.f:root?438.f:width))/2, top=(h-height)/2;
    int selected=-1;
    if (root) {
        menu.root=std::clamp(menu.root+dy,0,4);
        if (accept) selected=menu.root;
    }
    if (root || split) {
        int hit=menu.draw_root(c,left,top,height);
        if (hit>=0 && menu.screen!=Screen::Restart) selected=hit;
    }
    if (selected>=0) menu.select(selected);
    else if (!root) menu.draw_panel(c,left+(split?472:0),top,width,height,dy,dx,accept);
    ImGui::End();
    if (menu.closing || loaded) { Hide(); return false; }
    return true;
}

PopupMenuScene g_popup_menu;
