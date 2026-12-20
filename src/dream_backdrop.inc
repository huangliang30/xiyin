    // A soft field of two overlapping panes and the light along their bevel.
    // We only tint the rendered background; text and controls are drawn later.
    void dreamyBackdrop(Box art,float bottom,bool stacked,float phase,float pulse,C primary,C secondary) {
        if(W<=1.f||bottom<=1.f||art.w<=1.f||art.h<=1.f)return;
        pulse=sat(pulse);
        constexpr int nx=36,ny=24;
        const float scaleX=std::max(100.f,art.w);
        const float scaleY=std::max(112.f,art.h);
        const float centerX=art.midX(),centerY=art.midY();
        const float lean=.48f+.10f*std::sin(phase);
        const float drift=.19f*std::sin(phase+.56f);
        const float lift=.13f*std::cos(phase-1.1f);
        const float aperture=1.f+.16f*pulse;
        // Use the track colors but lift their darkest tones like clear
        // material catches light. No dependence on the application's accent.
        const C pearl=rgb(s.dark?0xdde7ff:0xfffaf3);
        const C frontColor=mix(primary,pearl,s.dark?.32f:.24f);
        const C backColor=mix(secondary,pearl,s.dark?.36f:.29f);
        const C highlight=mix(mix(primary,secondary,.39f),pearl,.73f);
        auto* dl=d();
        dl->PushClipRect(v(0,0),v(W,bottom),true);
        C pane[(nx+1)*(ny+1)]{};
        for(int j=0;j<=ny;++j)for(int i=0;i<=nx;++i){
            const float x=W*i/nx,y=bottom*j/ny;
            const float px=(x-centerX)/scaleX,py=(y-centerY)/scaleY;
            const float t=(px+.42f*py-drift)/aperture;
            const float edge=py+lean*px+.43f+lift+.13f*t*t;
            const float echo=py-.36f*px-.41f+.19f*drift-.08f*t*t;
            // Broad frosted body, a lower translucent fold, and diffuse
            // highlights. No outlined geometry or oscillating line strokes.
            const float extent=1.f-smooth(std::abs(t)/1.64f);
            const float paneBody=extent*(1.f-smooth(std::abs(edge-.14f)/.68f));
            const float fold=extent*(1.f-smooth(std::abs(echo+.18f)/.82f))*.77f;
            const float bevel=extent*extent*(1.f-smooth(std::abs(edge+.24f)/(.175f+.045f*pulse)));
            const float diffusion=1.f-smooth(std::abs(px+.24f-drift)/1.65f);
            const float grainFree=(1.f-smooth(std::abs(py-.12f)/1.39f))*diffusion;
            const float breath=s.dark?.88f+.24f*pulse:.88f+.18f*pulse;
            const float pigment=(.21f*paneBody+.18f*fold+.12f*grainFree)*breath;
            const float sheen=(s.dark?.31f:.21f)*bevel*(.84f+.31f*pulse);
            const float protect=stacked?1.f-.94f*smooth((y-art.bottom()+20.f)/107.f):
                1.f-.92f*smooth((x-W*.47f)/std::max(42.f,W*.33f));
            const float top=smooth((y-chromeHeight()*.20f)/std::max(38.f,chromeHeight()+25.f));
            const float fade=smooth((bottom-y)/std::max(34.f,bottom*.16f));
            const C color=mix(mix(frontColor,backColor,fold/(paneBody+fold+.001f)),highlight,sheen/(pigment+sheen+.001f));
            pane[j*(nx+1)+i]=alpha(color,std::min(.71f,(pigment+sheen)*protect*top*fade*1.35f));
        }
        const auto paintPane=[&](){
            dl->PrimReserve(nx*ny*6,(nx+1)*(ny+1));
            const unsigned base=dl->_VtxCurrentIdx;
            for(int j=0;j<ny;++j)for(int i=0;i<nx;++i){
                const unsigned a=base+j*(nx+1)+i,b=a+1,c=a+(nx+1),e=c+1;
                dl->PrimWriteIdx(ImDrawIdx(a));dl->PrimWriteIdx(ImDrawIdx(b));dl->PrimWriteIdx(ImDrawIdx(e));
                dl->PrimWriteIdx(ImDrawIdx(a));dl->PrimWriteIdx(ImDrawIdx(e));dl->PrimWriteIdx(ImDrawIdx(c));
            }
            const auto whiteUv=ImGui::GetFontTexUvWhitePixel();
            for(int j=0;j<=ny;++j)for(int i=0;i<=nx;++i){
                const auto& p=pane[j*(nx+1)+i];
                dl->PrimWriteVtx(v(W*i/nx,bottom*j/ny),whiteUv,p);
            }
        };
        paintPane();
        dl->PopClipRect();
    }
