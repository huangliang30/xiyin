// Factory values from the supplied NeteaseMusic Glass profile. Order matches GlassRole.
inline constexpr std::array<std::array<GlassValues,glassRoles>,2> glassFactory={{
    {{ // dark
        GlassValues{-70,-16,83,94,37,100,0,2}, // home
        GlassValues{55,0,58,95,6,100,0,2}, // transport
        GlassValues{57,3,83,61,125,100,0,4}, // queue
        GlassValues{83,3,51,75,50,100,0,1}, // sidebar
        GlassValues{60,-39,62,100,84,100,0,1}, // song
        GlassValues{26,3,62,96,124,100,0,1}, // queueSong
        GlassValues{21,4,42,91,40,100,0,0}, // heroButton
        GlassValues{11,2,36,88,83,100,0,0}, // previous
        GlassValues{11,2,44,88,83,100,0,0}, // play
        GlassValues{11,2,36,88,83,100,0,0}, // next
        GlassValues{11,2,36,88,83,100,0,0}, // shuffle
        GlassValues{11,2,36,88,83,100,0,0}, // repeat
        GlassValues{6,1,22,94,88,100,0,0}, // seek
        GlassValues{6,1,22,94,88,100,0,0}, // volume
        GlassValues{83,-24,84,100,211,99,8,1}, // cover
        GlassValues{-81,-18,56,96,205,100,0,1}, // activeLyric
        GlassValues{9,1,27,89,4,100,0,0}, // viewAll
        GlassValues{75,-8,72,81,184,100,0,1}, // search
    }},
    {{ // light
        GlassValues{21,4,85,91,40,100,0,0}, // home
        GlassValues{21,4,67,91,40,100,0,0}, // transport
        GlassValues{13,3,83,69,69,100,0,0}, // queue
        GlassValues{27,-7,51,100,58,100,0,1}, // sidebar
        GlassValues{17,3,62,91,58,100,0,0}, // song
        GlassValues{17,3,62,91,58,100,0,0}, // queueSong
        GlassValues{21,4,42,91,40,100,0,0}, // heroButton
        GlassValues{11,2,36,88,83,100,0,0}, // previous
        GlassValues{11,2,44,88,83,100,0,0}, // play
        GlassValues{11,2,36,88,83,100,0,0}, // next
        GlassValues{11,2,36,88,83,100,0,0}, // shuffle
        GlassValues{11,2,36,88,83,100,0,0}, // repeat
        GlassValues{6,1,22,94,88,100,0,0}, // seek
        GlassValues{6,1,22,94,88,100,0,0}, // volume
        GlassValues{-15,3,84,98,15,100,8,0}, // cover
        GlassValues{12,2,56,91,42,100,0,0}, // activeLyric
        GlassValues{9,1,27,89,52,100,0,0}, // viewAll
        GlassValues{12,2,42,87,44,100,0,0}, // search
    }},
}};
static_assert([]{
    for(const auto& theme:glassFactory)for(size_t role=0;role<theme.size();++role){
        for(size_t i=0;i<FieldCount;++i)if(theme[role][i]<glassSliders[i].low||theme[role][i]>glassSliders[i].high)return false;
        if(theme[role][MaterialMode]<0||theme[role][MaterialMode]>5)return false;
        if(role!=static_cast<size_t>(GlassRole::Cover)&&theme[role][OrbitPx]!=0)return false;
    }
    return true;
}());
