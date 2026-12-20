// Included by lyrics_service.cpp inside its anonymous namespace. Reuses the
// same bounded PSRAM document, normalization and word projection as LRC.
enum class LyricsFormat : uint8_t { Lrc, Srt, Ass };

struct LyricsSubtitleCue {
    uint32_t start = 0, end = 0;
    const char *body = nullptr, *finish = nullptr;
};

static bool subtitle_space(char c) { return c == ' ' || c == '\t'; }

static void subtitle_trim(const char *&p, const char *&end)
{
    while (p < end && subtitle_space(*p)) ++p;
    while (end > p && subtitle_space(end[-1])) --end;
}

static bool subtitle_iequal(const char *p, const char *end, const char *literal)
{
    if (size_t(end-p) != strlen(literal)) return false;
    while (p < end) {
        char a = *p++, b = *literal++;
        if (a >= 'A' && a <= 'Z') a += 'a'-'A';
        if (b >= 'A' && b <= 'Z') b += 'a'-'A';
        if (a != b) return false;
    }
    return true;
}

static const char *subtitle_next_line(const char *p, const char *end)
{
    if (p < end && *p == '\r') ++p;
    if (p < end && *p == '\n') ++p;
    return p;
}

// Strict subtitle timestamp: H:MM:SS.cc (ASS) / HH:MM:SS,mmm (SRT).
static bool subtitle_timestamp(const char *p, const char *end, bool ass, uint32_t *ms)
{
    subtitle_trim(p,end);
    uint32_t h=0,m=0,s=0,f=0;
    if (!parse_uint_component(p,end,&h) || p==end || *p++!=':' ||
        !parse_uint_component(p,end,&m) || m>=60U || p==end || *p++!=':' ||
        !parse_uint_component(p,end,&s) || s>=60U || p==end ||
        *p++!=(ass ? '.' : ',')) return false;
    const char *fraction=p;
    if (!parse_uint_component(p,end,&f) || p!=end || p-fraction!=(ass ? 2 : 3)) return false;
    const uint64_t total = uint64_t(h)*3600000ULL + uint64_t(m)*60000ULL +
        uint64_t(s)*1000ULL + uint64_t(f)*(ass ? 10U : 1U);
    if (total>=UINT32_MAX) return false;
    *ms=static_cast<uint32_t>(total);
    return true;
}

static bool subtitle_srt_header(const char *p, const char *end, LyricsSubtitleCue &cue)
{
    static constexpr char arrow_token[] = "-->";
    const char *arrow = std::search(p,end,arrow_token,arrow_token+3);
    if (arrow==end) return false;
    const char *right=arrow+3;
    while (right<end && subtitle_space(*right)) ++right;
    const char *finish=right;
    while (finish<end && !subtitle_space(*finish)) ++finish;
    return subtitle_timestamp(p,arrow,false,&cue.start) &&
        subtitle_timestamp(right,finish,false,&cue.end) && cue.end>cue.start;
}

template<typename Emit>
static esp_err_t subtitle_visit_cues(const char *data, size_t size, LyricsFormat format, Emit emit)
{
    const char *end=data+size;
    bool events=false;
    // Standard ASS Text is final (commas in its payload are literal). Accept
    // arbitrary order of other fields when described by an Events Format row.
    int fields=0, start_col=-1, end_col=-1, text_col=-1;
    for (const char *p=data;p<end;) {
        const char *line_end=lyrics_line_end(p,end);
        const char *next=subtitle_next_line(line_end,end);
        const char *a=p,*b=line_end;
        subtitle_trim(a,b);
        LyricsSubtitleCue cue{};
        if (format==LyricsFormat::Srt) {
            if (subtitle_srt_header(a,b,cue)) {
                cue.body=next;
                const char *q=next;
                // Blank line terminates the cue; preserve multiple text rows.
                while (q<end) {
                    const char *e=lyrics_line_end(q,end);
                    const char *x=q,*y=e;
                    subtitle_trim(x,y);
                    if (x==y) break;
                    LyricsSubtitleCue other{};
                    if (subtitle_srt_header(x,y,other)) break;
                    q=subtitle_next_line(e,end);
                }
                cue.finish=q;
                if (cue.finish>cue.body) {
                    const esp_err_t r=emit(cue);
                    if (r!=ESP_OK) return r;
                }
                next=q;
            }
        } else if (a<b) {
            if (*a=='[' && b[-1]==']') {
                events=subtitle_iequal(a,b,"[Events]");
                fields=0; start_col=end_col=text_col=-1;
            } else if (events) {
                const char *colon=static_cast<const char *>(memchr(a,':',b-a));
                if (colon && subtitle_iequal(a,colon,"Format")) {
                    fields=0; start_col=end_col=text_col=-1;
                    for (const char *x=colon+1;x<b && fields<32;) {
                        const char *comma=static_cast<const char *>(memchr(x,',',b-x));
                        const char *y=comma?comma:b;
                        const char *name=x,*name_end=y; subtitle_trim(name,name_end);
                        if (subtitle_iequal(name,name_end,"Start")) start_col=fields;
                        if (subtitle_iequal(name,name_end,"End")) end_col=fields;
                        if (subtitle_iequal(name,name_end,"Text")) text_col=fields;
                        ++fields; x=comma?comma+1:b;
                    }
                    if (start_col<0 || end_col<0 || text_col!=fields-1 ||
                        start_col==end_col || fields>=32) fields=0;
                } else if (colon && fields && subtitle_iequal(a,colon,"Dialogue")) {
                    bool have_start=false,have_end=false;
                    const char *x=colon+1;
                    for (int col=0;col<fields;++col) {
                        const char *y=col==text_col?b:
                            static_cast<const char *>(memchr(x,',',b-x));
                        if (!y) break;
                        if (col==start_col) have_start=subtitle_timestamp(x,y,true,&cue.start);
                        if (col==end_col) have_end=subtitle_timestamp(x,y,true,&cue.end);
                        if (col==text_col) { cue.body=x; cue.finish=y; break; }
                        x=y+1;
                    }
                    if (have_start && have_end && cue.end>cue.start && cue.body && cue.body<cue.finish) {
                        const esp_err_t r=emit(cue);
                        if (r!=ESP_OK) return r;
                    }
                }
            }
        }
        p=next;
    }
    return ESP_OK;
}

// Recognize simple SRT formatting only, not arbitrary angle-bracket text.
static bool subtitle_srt_tag(const char *p,const char *end,const char **after,bool &newline)
{
    const char *close=lyrics_tag_end(p,end,'>');
    if (!close) return false;
    const char *name=p+1;
    if (name<close && *name=='/') ++name;
    const char *finish=name;
    while (finish<close && !subtitle_space(*finish) && *finish!='/') ++finish;
    newline=subtitle_iequal(name,finish,"br");
    if (!newline && !subtitle_iequal(name,finish,"i") && !subtitle_iequal(name,finish,"b") &&
        !subtitle_iequal(name,finish,"u") && !subtitle_iequal(name,finish,"s") &&
        !subtitle_iequal(name,finish,"font")) return false;
    *after=close+1;
    return true;
}

// Append normalized body segments without temporary per-cue buffers. For ASS,
// \k, \K, \kf and \ko are centiseconds of the following syllable. Unusable
// karaoke timing degrades the whole cue to line timing, never to invented timings.
static esp_err_t subtitle_append_cue(const LyricsSubtitleCue &cue,LyricsFormat format,
    LyricsDocument &doc,size_t capacity,uint32_t &text_used,uint32_t &words_used,
    uint32_t word_capacity)
{
    const uint32_t text_begin=text_used, word_begin=words_used;
    const uint32_t span=cue.end-cue.start;
    uint32_t elapsed=0, duration=0, segment_begin=text_used;
    bool timing_ok=doc.words!=nullptr, active=false, drawing=false;
    bool nonwhite=false,pending_space=false;
    auto append_text=[&](const char *p,const char *end)->esp_err_t {
        if (drawing || p==end) return ESP_OK;
        if (!nonwhite) while (p<end && subtitle_space(*p)) ++p;
        if (p==end) return ESP_OK;
        if (pending_space && text_used>text_begin && doc.text_pool[text_used-1]!=' ') {
            if (text_used+1>=capacity) return ESP_ERR_INVALID_SIZE;
            doc.text_pool[text_used++]=' ';
        }
        pending_space=false;
        uint32_t off=0;
        const esp_err_t result=lyrics_append_normalized_text(p,end,doc.text_pool,capacity,&text_used,&off,false);
        if (result!=ESP_OK) return result;
        --text_used;
        for (uint32_t i=off;i<text_used;++i) {
            if (!subtitle_space(doc.text_pool[i])) {
                nonwhite=true;
                if (!active) timing_ok=false;
            }
        }
        return ESP_OK;
    };
    auto finish_word=[&]() {
        if (!active) return;
        if (duration>span-elapsed) timing_ok=false;
        if (timing_ok && text_used>segment_begin) {
            if (words_used>=word_capacity) timing_ok=false;
            else doc.words[words_used++]={elapsed,elapsed+duration,
                segment_begin-text_begin,text_used-text_begin};
        }
        elapsed=duration>span-elapsed?span:elapsed+duration;
        active=false;
    };
    for (const char *p=cue.body;p<cue.finish;) {
        const char *after=nullptr;
        if (format==LyricsFormat::Ass && *p=='{') {
            const char *close=static_cast<const char *>(memchr(p,'}',cue.finish-p));
            if (close) {
                unsigned depth=0;
                for (const char *tag=p+1;tag<close;) {
                    const char token=*tag++;
                    if (token=='(') { ++depth; continue; }
                    if (token==')') { if (depth) --depth; continue; }
                    if (depth || token!='\\' || tag==close) continue;
                    const char code=*tag++;
                    const char *n=tag;
                    bool karaoke=code=='k'||code=='K';
                    if (karaoke && n<close && (*n=='f'||*n=='o')) ++n;
                    if (karaoke && n<close && *n=='t') { timing_ok=false; continue; }
                    if (code!='p' && !karaoke) continue;
                    uint32_t value=0;
                    if (!parse_uint_component(n,close,&value)) {
                        if (karaoke) timing_ok=false;
                        continue;
                    }
                    tag=n;
                    if (n<close && !subtitle_space(*n) && *n!='\\') {
                        if (karaoke) timing_ok=false;
                        continue;
                    }
                    if (code=='p') { drawing=value!=0U; continue; }
                    finish_word();
                    if (value>UINT32_MAX/10U) { timing_ok=false; value=0; }
                    duration=value*10U; active=true; segment_begin=text_used;
                }
                p=close+1; continue;
            }
            // There is no closing brace in the remainder of this cue.
            // Consume it once: do not repeatedly scan a malformed long line.
            timing_ok=false;
            const esp_err_t r=append_text(p,cue.finish);
            if (r!=ESP_OK) return r;
            break;
        }
        if (format==LyricsFormat::Ass && *p=='\\' && p+1<cue.finish &&
            (p[1]=='N'||p[1]=='n'||p[1]=='h')) {
            if (!drawing) pending_space=nonwhite;
            p+=2; continue;
        }
        if (format==LyricsFormat::Srt && *p=='<') {
            bool newline=false;
            if (subtitle_srt_tag(p,cue.finish,&after,newline)) {
                if (newline) pending_space=nonwhite;
                p=after; continue;
            }
        }
        if (*p=='\r'||*p=='\n') { if (!drawing) pending_space=nonwhite; ++p; continue; }
        const char *q=p+1;
        while (q<cue.finish && *q!='\r' && *q!='\n' &&
            (format==LyricsFormat::Ass ? *q!='{' && *q!='\\' : *q!='<')) ++q;
        const esp_err_t r=append_text(p,q);
        if (r!=ESP_OK) return r;
        p=q;
    }
    finish_word();
    if (!timing_ok) words_used=word_begin;
    if (!nonwhite) { text_used=text_begin; words_used=word_begin; return ESP_OK; }
    if (text_used>=capacity) return ESP_ERR_INVALID_SIZE;
    doc.text_pool[text_used++]='\0';
    doc.lines[doc.row_count]={cue.start,cue.start,text_begin,word_begin,
        words_used-word_begin,doc.row_count,cue.end-cue.start};
    ++doc.row_count;
    return ESP_OK;
}

static esp_err_t lyrics_parse_utf8_subtitle(const char *data,size_t size,LyricsFormat format,LyricsDocument *out)
{
    if (!data || !size || !out) return ESP_ERR_INVALID_ARG;
    if (size>3U*LYRICS_FILE_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
    uint32_t rows=0,words=0;
    auto ret=subtitle_visit_cues(data,size,format,[&](const LyricsSubtitleCue &cue) {
        if (++rows>LYRICS_MAX_ROWS) return ESP_ERR_INVALID_SIZE;
        if (format==LyricsFormat::Ass) {
            for (const char *p=cue.body;p+1<cue.finish && words<LYRICS_MAX_WORDS;++p)
                if (*p=='\\' && (p[1]=='k'||p[1]=='K')) ++words;
        }
        return ESP_OK;
    });
    if (ret!=ESP_OK || !rows) return ret==ESP_OK?ESP_ERR_NOT_FOUND:ret;
    LyricsDocument doc{};
    doc.explicit_gaps=true;
    const size_t capacity=size+4U;
    doc.lines=static_cast<LyricsLineRow *>(lyrics_psram_alloc(rows*sizeof(LyricsLineRow)));
    doc.text_pool=static_cast<char *>(lyrics_psram_alloc(capacity));
    if (words) doc.words=static_cast<LyricsWordRow *>(lyrics_psram_alloc(words*sizeof(LyricsWordRow)));
    if (!doc.lines || !doc.text_pool) { lyrics_document_release(&doc); return ESP_ERR_NO_MEM; }
    if (!doc.words) words=0;
    doc.text_pool[0]='\0';
    uint32_t text_used=1,words_used=0;
    ret=subtitle_visit_cues(data,size,format,[&](const LyricsSubtitleCue &cue) {
        return subtitle_append_cue(cue,format,doc,capacity,text_used,words_used,words);
    });
    if (ret!=ESP_OK || !doc.row_count) {
        lyrics_document_release(&doc); return ret==ESP_OK?ESP_ERR_NOT_FOUND:ret;
    }
    return lyrics_finalize_document(doc,doc.row_count,words_used,text_used,out);
}
