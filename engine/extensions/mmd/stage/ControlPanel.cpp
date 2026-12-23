#include "ControlPanel.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <ostream>
#include <stdexcept>
#ifdef SHINKOU_MMD_IMGUI
#include <windows.h>
#include <imgui.h>
#include <backends/imgui_impl_win32.h>
#endif

namespace shinkou::mmd {
#ifdef SHINKOU_MMD_IMGUI
namespace {
float dpi_scale(HWND hwnd) {
    const auto dpi = GetDpiForWindow(hwnd);
    RECT rect{};
    GetClientRect(hwnd,&rect);
    // Cap the HUD in small windows. Quantize resize steps to avoid baking
    // a new font atlas for every pixel of a live window resize.
    const float available=std::min(rect.right/1060.f,rect.bottom/548.f);
    return std::max(1.f,std::min(dpi/96.f,std::floor(available*4)*.25f));
}

void panel_style(float scale) {
    auto &style=ImGui::GetStyle();
    style=ImGuiStyle{};
    ImGui::StyleColorsDark();
    style.WindowPadding={16,14};
    style.FramePadding={8,6};
    style.ItemSpacing={8,9};
    style.WindowRounding=9;
    style.FrameRounding=5;
    style.GrabRounding=4;
    style.GrabMinSize=12;
    style.ScrollbarSize=11;
    style.WindowBorderSize=1;
    style.WindowMinSize={32,24};
    auto *c=style.Colors;
    const ImVec4 base{.052f,.067f,.103f,.963f}, surface{.116f,.141f,.202f,1};
    const ImVec4 hover{.175f,.227f,.31f,1}, active{.17f,.31f,.41f,1};
    const ImVec4 ice{.44f,.87f,.98f,1};
    c[ImGuiCol_WindowBg]=base;
    c[ImGuiCol_PopupBg]=base;
    c[ImGuiCol_Border]=c[ImGuiCol_Separator]={.24f,.29f,.37f,.8f};
    c[ImGuiCol_Text]={.93f,.95f,1,1};
    c[ImGuiCol_TextDisabled]={.65f,.71f,.81f,1};
    c[ImGuiCol_FrameBg]=c[ImGuiCol_Button]=surface;
    c[ImGuiCol_FrameBgHovered]=c[ImGuiCol_ButtonHovered]=c[ImGuiCol_HeaderHovered]=hover;
    c[ImGuiCol_FrameBgActive]=c[ImGuiCol_ButtonActive]=c[ImGuiCol_Header]=active;
    c[ImGuiCol_CheckMark]=c[ImGuiCol_SliderGrabActive]=ice;
    c[ImGuiCol_SliderGrab]={.26f,.62f,.76f,1};
    style.ScaleAllSizes(scale);
}
}

void ControlPanel::rebuild_fonts() {
    scale_=dpi_scale(static_cast<HWND>(window_));
    panel_style(scale_);
    auto &io=ImGui::GetIO();
    io.Fonts->Clear();
    wchar_t root[MAX_PATH]{};
    GetWindowsDirectoryW(root,MAX_PATH);
    auto path=std::filesystem::path(root)/L"Fonts/msyh.ttc";
    chinese_=false;
    ImFontConfig font;
    font.OversampleH=font.OversampleV=1;
    if (std::filesystem::is_regular_file(path)) {
        // Build a compact atlas for this panel. No redistributable font files required.
        ImFontGlyphRangesBuilder ranges;
        ranges.AddRanges(io.Fonts->GetGlyphRangesDefault());
        ranges.AddText("舞台控制收起实时画面灯光播放图形设置原生超分辨率质量平衡性能抗锯齿启用未可回退已不支持当前驱动备追踪反射强度高间接主霓虹体积雾泛镜头重参数景广角远近水旋转暂停继续声音静无轨物理切换独三人进新开始按空格键隐藏显示模式应遮挡选择保位载入中帧输出渲染点击变更短加默认效果全视距离关色运随闭返亮");
        static ImVector<ImWchar> glyphs;
        glyphs.clear();
        ranges.BuildRanges(&glyphs);
        chinese_=io.Fonts->AddFontFromFileTTF(path.string().c_str(),std::round(16*scale_),&font,glyphs.Data)!=nullptr;
        if (chinese_ && !io.Fonts->Build()) throw std::runtime_error("Panel font atlas failed");
    }
    if (!chinese_) {
        font.SizePixels=std::round(15*scale_);
        io.Fonts->AddFontDefault(&font);
        io.Fonts->Build();
    }
}

void ControlPanel::open(render::Renderer &renderer, void *hwnd) {
    IMGUI_CHECKVERSION();
    if (ImGui::GetCurrentContext() || renderer.imgui_ready())
        throw std::runtime_error("An ImGui game context is already active");
    ImGui::CreateContext();
    renderer_=&renderer;
    window_=hwnd;
    auto &io=ImGui::GetIO();
    io.IniFilename=nullptr;
    io.LogFilename=nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    rebuild_fonts();
    platform_=ImGui_ImplWin32_Init(hwnd);
    if (!platform_ || !renderer.initialize_imgui())
        throw std::runtime_error("Unable to initialize ImGui on the selected graphics adapter");
}

ControlPanel::~ControlPanel() {
    if (!renderer_) return;
    renderer_->set_imgui_draw_data(nullptr);
    renderer_->shutdown_imgui();
    if (platform_) ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
}
bool ControlPanel::capture_keyboard() const {
    return renderer_ && (ImGui::GetIO().WantTextInput || ImGui::IsAnyItemActive() ||
        ImGui::IsPopupOpen("",ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
}

void ControlPanel::draw(Controls &c, PanelFrame &p, std::ostream *trace) {
    using namespace ImGui;
    using D=render::DlssMode;
    if (scale_!=dpi_scale(static_cast<HWND>(window_))) {
        renderer_->invalidate_imgui_fonts();
        rebuild_fonts();
    }
    if (!renderer_->new_imgui_frame()) throw std::runtime_error("ImGui GPU frame failed");
    ImGui_ImplWin32_NewFrame();
    NewFrame();
    const auto tr=[&](const char *zh,const char *en) {return chinese_?zh:en;};
    const auto size=p.embedded ? ImVec2(float(p.width),float(p.height)) : GetIO().DisplaySize;
    const float u=scale_;
    const auto aspect=std::clamp(size.x/(760*u),.94f,1.f);
    const float gap=std::min(18*u,size.x*.023f);
    const float width=std::max(1.f,std::min(size.x-2*gap,(c.minimized?148.f:344.f)*u*aspect));
    SetNextWindowPos({p.originX+gap,p.originY+gap});
    SetNextWindowSize({width,0});
    SetNextWindowSizeConstraints({width,0},{width,std::max(44*u,size.y-2*gap)});
    const auto flags=ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_AlwaysAutoResize;
    const ImVec4 ice{.45f,.87f,.99f,1};
    int labels=0;
    if (Begin("##shinkou-stage",nullptr,flags)) {
        if (c.minimized) {
            if (Button(tr("舞台控制","Controls"),{-1,0})) c.minimized=false;
            ++labels;
        } else {
            const auto row=[&](const char *name) {
                AlignTextToFramePadding();
                TextUnformatted(name);
                SameLine(std::min(106*u,GetWindowWidth()*.35f));
                SetNextItemWidth(-1);
                ++labels;
            };
            const auto slider=[&](const char *name,float &value,float lo,float hi,const char *fmt="%.2f") {
                PushID(name);
                row(name);
                bool changed=SliderFloat("##value",&value,lo,hi,fmt,ImGuiSliderFlags_AlwaysClamp);
                PopID();
                return changed;
            };
            const auto pair=[&](const char *name,bool selected,float w) {
                if (selected) {
                    PushStyleColor(ImGuiCol_Button,ImVec4(.115f,.29f,.39f,1));
                    PushStyleColor(ImGuiCol_Text,ice);
                }
                bool hit=Button(name,{w,0});
                if (selected) PopStyleColor(2);
                ++labels;
                return hit;
            };
            AlignTextToFramePadding();
            TextColored(ice,"SHINKOU");
            SameLine();
            if (p.paused) TextDisabled("%s",tr("暂停","Paused"));
            else if (p.fps>0) Text("%d FPS",p.fps);
            else TextDisabled("-- FPS");
            SameLine(GetWindowWidth()-GetStyle().WindowPadding.x-58*u);
            if (Button(tr("收起","Hide"),{58*u,0})) c.minimized=true;
            const char *mode=p.ngx?(c.dlss==D::DLAA?"DLAA":"DLSS"):
                             c.dlss!=D::Off?"TAA":p.samples>1?"MSAA":"Native";
            TextDisabled("%s   %ux%u  >  %ux%u",mode,p.sourceWidth,p.sourceHeight,p.width,p.height);
            labels+=4;
            const auto w=(GetContentRegionAvail().x-2*GetStyle().ItemSpacing.x)/3;
            const char *tabs[]={tr("画面","Graphics"),tr("灯光","Lights"),tr("镜头","Camera")};
            for (int i=0;i<3;++i) {
                if (i) SameLine();
                if (pair(tabs[i],i==c.tab,w)) c.tab=i;
            }
            Separator();
            if (c.tab==0 && p.embedded) {
                TextDisabled("%s   %ux%u",tr("输出","Output"),p.width,p.height);
                slider(tr("泛光","Bloom"),c.bloom,0,1.8f);
                Checkbox(tr("体积雾","Volumetric fog"),&c.fog);
                slider(tr("雾强度","Density"),c.fogDensity,0,.06f,"%.3f");
            } else if (c.tab==0) {
                const char *names[]={tr("原生","Native"),tr("DLSS 质量","DLSS Quality"),
                    tr("DLSS 平衡","DLSS Balanced"),tr("DLSS 性能","DLSS Performance"),"DLAA"};
                const D modes[]={D::Off,D::Quality,D::Balanced,D::Performance,D::DLAA};
                int index=0;
                for (int i=0;i<5;++i) if (modes[i]==c.dlss) index=i;
                char output[48];
                std::snprintf(output,sizeof(output),"%u x %u",p.width,p.height);
                row(tr("输出","Output"));
                if (BeginCombo("##resolution",output)) {
                    for (int height : {720,1080,1440}) {
                        const int width=height*16/9;
                        std::snprintf(output,sizeof(output),"%d x %d",width,height);
                        if (Selectable(output,p.width==unsigned(width) && p.height==unsigned(height))) {
                            auto hwnd=static_cast<HWND>(window_);
                            if (IsZoomed(hwnd)) ShowWindow(hwnd,SW_RESTORE);
                            RECT rect{0,0,width,height};
                            AdjustWindowRectExForDpi(&rect,DWORD(GetWindowLongPtrW(hwnd,GWL_STYLE)),
                                FALSE,DWORD(GetWindowLongPtrW(hwnd,GWL_EXSTYLE)),GetDpiForWindow(hwnd));
                            MONITORINFO mon{sizeof(MONITORINFO)};
                            GetMonitorInfoW(MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST),&mon);
                            int w=rect.right-rect.left,h=rect.bottom-rect.top;
                            auto &r=mon.rcWork;
                            SetWindowPos(hwnd,nullptr,r.left+std::max(0,int(r.right-r.left-w)/2),
                                r.top+std::max(0,int(r.bottom-r.top-h)/2),w,h,SWP_NOZORDER|SWP_NOACTIVATE);
                        }
                    }
                    EndCombo();
                }
                row(tr("抗锯齿","AA mode"));
                if (BeginCombo("##quality",names[index])) {
                    for (int i=0;i<5;++i) {
                        BeginDisabled(i>0 && !p.available);
                        if (Selectable(names[i],index==i) && index!=i) {
                            c.dlss=modes[i];
                            p.reconfigure=true;
                        }
                        EndDisabled();
                    }
                    EndCombo();
                }
                if (c.dlss!=D::Off && !p.ngx)
                    TextWrapped("%s",tr("DLSS 未启用  /  已回退 TAA","DLSS inactive  /  using TAA"));
                else if (!p.available)
                    TextDisabled("%s",tr("DLSS 不可用","DLSS unavailable"));
                BeginDisabled(!p.dxr);
                Checkbox(tr("实时光追  DXR","Ray tracing  DXR"),&c.rays);
                BeginDisabled(!c.rays);
                slider(tr("反射","Reflection"),c.reflections,0,4);
                slider(tr("高光","Specular"),c.specular,0,2);
                BeginDisabled(!p.gi);
                slider(tr("间接光","Indirect"),c.indirectLight,0,3);
                EndDisabled();
                EndDisabled();
                EndDisabled();
            } else if (c.tab==1) {
                slider(tr("主光","Key light"),c.keyLight,0,2);
                slider(tr("霓虹","Neon"),c.neon,0,2);
                slider(tr("泛光","Bloom"),c.bloom,0,1.8f);
                Checkbox(tr("体积雾","Volumetric fog"),&c.fog);
                BeginDisabled(!c.fog);
                slider(tr("雾强度","Density"),c.fogDensity,0,.06f,"%.3f");
                EndDisabled();
            } else {
                p.resetHistory |= Checkbox(tr("全景","Wide camera"),&c.wide);
                slider(tr("距离","Distance"),c.zoom,.75f,1.45f);
                slider(tr("水平旋转","Orbit"),c.yaw,-.55f,.55f);
                bool physics=p.physics;
                p.togglePhysics=Checkbox(tr("角色物理","Character physics"),&physics);
            }
            if (Button(tr("重置参数","Reset controls"),{-1,0})) {
                const Controls defaults;
                c.keyLight=c.neon=c.zoom=1;
                c.yaw=0;
                c.bloom=defaults.bloom;
                c.fogDensity=defaults.fogDensity;
                c.fog=true;
                c.wide=!p.solo;
                c.reflections=defaults.reflections;
                c.specular=defaults.specular;
                c.indirectLight=defaults.indirectLight;
                p.resetHistory=true;
            }
            Separator();
            const int t=int(p.time),end=int(p.duration);
            TextUnformatted(p.solo?"SOLO":"EVERYBODY");
            SameLine();
            TextDisabled("%02d:%02d  /  %02d:%02d",t/60,t%60,end/60,end%60);
            float playhead=float(p.time);
            SetNextItemWidth(-1);
            if (SliderFloat("##playhead",&playhead,0,float(p.duration),"",ImGuiSliderFlags_NoInput)) {
                p.time=playhead;
                p.seek=true;
            }
            p.togglePause=pair(p.paused?tr("继续","Resume"):tr("暂停","Pause"),true,w);
            SameLine();
            BeginDisabled(!p.hasAudio);
            p.toggleMute=pair(!p.hasAudio?tr("无音轨","No audio"):
                              p.muted?tr("开声音","Unmute"):tr("静音","Mute"),false,w);
            EndDisabled();
            if(!p.embedded){
                SameLine();
                p.switchDance=pair(p.solo?tr("三人舞","Trio"):tr("独舞","Solo"),false,w);
            }
            labels+=3;
        }
    }
    End();
    Render();
    auto *data=GetDrawData();
    if(p.embedded) for (int i=0;i<data->CmdListsCount;++i) {
        for (auto &cmd : data->CmdLists[i]->CmdBuffer) {
            auto &clip=cmd.ClipRect;
            clip.x=std::max(clip.x,p.originX); clip.y=std::max(clip.y,p.originY);
            clip.z=std::min(clip.z,p.originX+p.width); clip.w=std::min(clip.w,p.originY+p.height);
        }
    }
    renderer_->set_imgui_draw_data(data);
    if (trace) {
        int commands=0;
        for (int i=0;i<data->CmdListsCount;++i) commands+=data->CmdLists[i]->CmdBuffer.Size;
        *trace<<"ui=imgui win32="<<platform_<<" dpi="<<GetDpiForWindow(static_cast<HWND>(window_))/96.f<<" scale="<<scale_<<" tab="<<c.tab
              <<" labels="<<labels<<" commands="<<commands<<" vertices="<<data->TotalVtxCount
              <<" mouse="<<GetIO().WantCaptureMouse<<" keys="<<GetIO().WantCaptureKeyboard<<std::endl;
    }
}
#else
ControlPanel::~ControlPanel() = default;
void ControlPanel::open(render::Renderer &,void *) {}
void ControlPanel::draw(Controls &,PanelFrame &,std::ostream *) {}
bool ControlPanel::capture_keyboard() const { return false; }
#endif
} // namespace shinkou::mmd
