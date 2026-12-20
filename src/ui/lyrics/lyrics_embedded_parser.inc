// Only UTF-8 text and ID3 payloads, not the audio stream. Included after
// the normal LRC parser; all allocations use the same PSRAM-only allocator.
template<class Emit>
static esp_err_t lyrics_visit_plain_rows(const char *data,size_t size,Emit emit)
{
    const char *limit=data+size;
    for (const char *p=data;p<limit;) {
        const char *finish=lyrics_line_end(p,limit);
        const char *start=p;
        unsigned units=0;
        while (p<finish) {
            uint32_t cp=0; size_t n=0;
            if (TextEncoding::decode_one(TextEncoding::Encoding::Utf8,
                    reinterpret_cast<const uint8_t *>(p),finish-p,0,&cp,&n)!=TextEncoding::DecodeResult::Ok || !n)
                return ESP_ERR_INVALID_RESPONSE;
            const unsigned width=cp>=0x2e80U?2U:1U;
            // Manual reading only: bound each row conservatively for the 460px screen.
            if (units && units+width>28U) {
                const esp_err_t r=emit(start,p); if (r!=ESP_OK) return r;
                start=p; units=0;
            }
            units+=width; p+=n;
        }
        if (p>start) { const esp_err_t r=emit(start,p); if (r!=ESP_OK) return r; }
        p=lyrics_next_line(finish,limit);
    }
    return ESP_OK;
}

static esp_err_t lyrics_parse_utf8_plain(const char *data,size_t size,LyricsDocument *out)
{
    if (!data || !size || size>3U*LYRICS_FILE_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
    uint32_t rows=0;
    auto ret=lyrics_visit_plain_rows(data,size,[&](const char *,const char *) {
        return ++rows>LYRICS_MAX_ROWS?ESP_ERR_INVALID_SIZE:ESP_OK;
    });
    if (ret!=ESP_OK || !rows) return ret==ESP_OK?ESP_ERR_NOT_FOUND:ret;
    LyricsDocument doc{}; doc.unsynced=true;
    doc.lines=static_cast<LyricsLineRow *>(lyrics_psram_alloc(rows*sizeof(LyricsLineRow)));
    const size_t capacity=size+rows+1U;
    doc.text_pool=static_cast<char *>(lyrics_psram_alloc(capacity));
    if (!doc.lines || !doc.text_pool) { lyrics_document_release(&doc); return ESP_ERR_NO_MEM; }
    doc.text_pool[0]=0; uint32_t used=1;
    ret=lyrics_visit_plain_rows(data,size,[&](const char *a,const char *b) -> esp_err_t {
        uint32_t off=used;
        const esp_err_t r=lyrics_append_normalized_text(a,b,doc.text_pool,capacity,&used,&off);
        if (r!=ESP_OK) return r;
        if (!doc.text_pool[off]) { used=off; return ESP_OK; }
        doc.lines[doc.row_count]={0,0,off,0,0,doc.row_count,LYRICS_UNKNOWN_END};
        ++doc.row_count; return ESP_OK;
    });
    if (ret!=ESP_OK || !doc.row_count) {
        lyrics_document_release(&doc); return ret==ESP_OK?ESP_ERR_NOT_FOUND:ret;
    }
    doc.line_count=doc.row_count; doc.text_pool_size=used;
    *out=doc; return ESP_OK;
}

struct LyricsId3Codec {
    uint8_t encoding=0;
    bool endian_known=false;
    bool little=false;
};

// ID3 encoding 1 inherits the descriptor's BOM if subsequent strings omit it.
template<class Emit>
static esp_err_t lyrics_id3_decode(LyricsId3Codec &codec,const uint8_t *p,size_t size,Emit emit)
{
    if (codec.encoding>3U) return ESP_ERR_NOT_SUPPORTED;
    size_t pos=0;
    TextEncoding::Encoding enc=TextEncoding::Encoding::Utf8;
    if (codec.encoding==1U || codec.encoding==2U) {
        if (size>=2U && codec.encoding==1U) {
            if (p[0]==0xffU && p[1]==0xfeU) { codec.little=true; codec.endian_known=true; pos=2; }
            else if (p[0]==0xfeU && p[1]==0xffU) { codec.little=false; codec.endian_known=true; pos=2; }
        }
        if (codec.encoding==1U && !codec.endian_known && size) return ESP_ERR_INVALID_RESPONSE;
        enc=codec.encoding==1U && codec.little?TextEncoding::Encoding::Utf16Le:TextEncoding::Encoding::Utf16Be;
    } else if (codec.encoding==3U && size>=3U &&
        p[0]==0xefU && p[1]==0xbbU && p[2]==0xbfU) pos=3;
    while (pos<size) {
        uint32_t cp=0; size_t n=1;
        if (codec.encoding==0U) cp=p[pos];
        else if (TextEncoding::decode_one(enc,p,size,pos,&cp,&n)!=TextEncoding::DecodeResult::Ok || !n)
            return ESP_ERR_INVALID_RESPONSE;
        pos+=n;
        if (!cp) continue;
        const esp_err_t ret=emit(cp); if (ret!=ESP_OK) return ret;
    }
    return ESP_OK;
}

static bool lyrics_id3_string(const uint8_t *data,size_t size,size_t &pos,uint8_t encoding,
                              const uint8_t **text,size_t *bytes)
{
    const size_t start=pos;
    const size_t unit=encoding==1U||encoding==2U?2U:1U;
    while (pos+unit<=size) {
        if (!data[pos] && (unit==1U || !data[pos+1])) {
            *text=data+start; *bytes=pos-start; pos+=unit; return true;
        }
        pos+=unit;
    }
    return false;
}

static esp_err_t lyrics_parse_embedded_text(const char *data,size_t size,LyricsDocument *out)
{
    if (size>=3U && !memcmp(data,"\xef\xbb\xbf",3)) {data+=3;size-=3;}
    while (size && data[size-1]=='\0') --size;
    if (!size) return ESP_ERR_NOT_FOUND;
    const esp_err_t ret=lyrics_parse_utf8_lrc(data,size,out);
    if (ret!=ESP_ERR_NOT_FOUND) return ret;
    return lyrics_parse_utf8_plain(data,size,out);
}

static esp_err_t lyrics_parse_uslt(const uint8_t *data,size_t size,LyricsId3Codec codec,
                                   size_t pos,LyricsDocument *out)
{
    const size_t capacity=(size-pos)*2U+1U;
    auto *text=static_cast<char *>(lyrics_psram_alloc(capacity));
    if (!text) return ESP_ERR_NO_MEM;
    // UTF-16 text may have an optional terminal NUL; do not expose descriptor
    // or encoding/language bytes as lyrics.
    size_t used=0;
    const esp_err_t decode=lyrics_id3_decode(codec,data+pos,size-pos,[&](uint32_t cp) {
        char bytes[4]={}; const size_t n=TextEncoding::encode_utf8(cp,bytes);
        if (!n || n>capacity-used-1U) return ESP_ERR_INVALID_SIZE;
        memcpy(text+used,bytes,n); used+=n; return ESP_OK;
    });
    text[used]=0;
    const esp_err_t ret=decode==ESP_OK?lyrics_parse_embedded_text(text,used,out):decode;
    heap_caps_free(text);
    return ret;
}

// SYLT milliseconds, not MPEG frame counts. Group word fragments only when
// exporter supplied line breaks; otherwise each timestamp is a separate row.
static esp_err_t lyrics_parse_sylt(const uint8_t *data,size_t size,LyricsId3Codec codec,
                                   size_t start,LyricsDocument *out)
{
    uint32_t count=0,previous=0;
    bool has_break=false;
    auto input_codec=codec;
    for (size_t pos=start;pos<size;) {
        const uint8_t *text=nullptr; size_t n=0;
        if (!lyrics_id3_string(data,size,pos,codec.encoding,&text,&n) || size-pos<4U)
            return ESP_ERR_INVALID_RESPONSE;
        const uint32_t time=(uint32_t(data[pos])<<24)|(uint32_t(data[pos+1])<<16)|
            (uint32_t(data[pos+2])<<8)|data[pos+3]; pos+=4;
        if (time==UINT32_MAX || (count && time<previous) || ++count>LYRICS_MAX_WORDS)
            return ESP_ERR_INVALID_RESPONSE;
        previous=time;
        const esp_err_t ret=lyrics_id3_decode(codec,text,n,[&](uint32_t cp) {
            if (cp=='\r'||cp=='\n') has_break=true;
            return ESP_OK;
        });
        if (ret!=ESP_OK) return ret;
    }
    if (!count) return ESP_ERR_NOT_FOUND;
    LyricsDocument doc{};
    doc.lines=static_cast<LyricsLineRow *>(lyrics_psram_alloc(count*sizeof(LyricsLineRow)));
    doc.words=static_cast<LyricsWordRow *>(lyrics_psram_alloc(count*sizeof(LyricsWordRow)));
    const size_t capacity=size*2U+count+2U;
    doc.text_pool=static_cast<char *>(lyrics_psram_alloc(capacity));
    if (!doc.lines || !doc.text_pool) { lyrics_document_release(&doc); return ESP_ERR_NO_MEM; }
    codec=input_codec;
    uint32_t used=1,word_count=0,last_word_row_start=0;
    doc.text_pool[0]=0;
    bool next_break=true;
    // Decode each segment directly into the text pool. No per-syllable heap.
    for (size_t pos=start;pos<size;) {
        const uint8_t *text=nullptr; size_t n=0;
        if (!lyrics_id3_string(data,size,pos,codec.encoding,&text,&n) || size-pos<4U) {
            lyrics_document_release(&doc); return ESP_ERR_INVALID_RESPONSE;
        }
        const uint32_t time=(uint32_t(data[pos])<<24)|(uint32_t(data[pos+1])<<16)|
            (uint32_t(data[pos+2])<<8)|data[pos+3]; pos+=4;
        bool new_row=next_break||!has_break||!doc.row_count;
        bool got_text=false,trailing_break=false;
        uint32_t begin=used;
        const esp_err_t ret=lyrics_id3_decode(codec,text,n,[&](uint32_t cp) {
            if (cp=='\r'||cp=='\n') {
                if (!got_text) new_row=true;
                trailing_break=true; return ESP_OK;
            }
            cp=TextEncoding::normalize_plain_text_codepoint(cp);
            if (!cp) return ESP_OK;
            if (!got_text) {
                if (new_row) {
                    if (doc.row_count) doc.text_pool[used++]=0;
                    doc.lines[doc.row_count]={time,time,used,word_count,0,doc.row_count,LYRICS_UNKNOWN_END};
                    ++doc.row_count; begin=used;
                }
                if (doc.words && word_count) {
                    auto &prev=doc.words[word_count-1U];
                    prev.end_ms=time-last_word_row_start;
                }
                got_text=true;
            }
            if (trailing_break && used>begin && doc.text_pool[used-1]!=' ') {
                if (used>=capacity-1U) return ESP_ERR_INVALID_SIZE;
                doc.text_pool[used++]=' ';
            }
            trailing_break=false;
            char bytes[4]={}; const size_t bytes_used=TextEncoding::encode_utf8(cp,bytes);
            if (!bytes_used || bytes_used>capacity-used-1U) return ESP_ERR_INVALID_SIZE;
            memcpy(doc.text_pool+used,bytes,bytes_used); used+=bytes_used; return ESP_OK;
        });
        if (ret!=ESP_OK) { lyrics_document_release(&doc); return ret; }
        if (got_text && doc.words && used>begin) {
            auto &row=doc.lines[doc.row_count-1];
            doc.words[word_count++]={time-row.time_ms,LYRICS_UNKNOWN_END,
                begin-row.text_off,used-row.text_off};
            ++row.word_count;
            last_word_row_start=row.time_ms;
        }
        next_break=trailing_break||(!got_text&&new_row);
    }
    if (!doc.row_count) { lyrics_document_release(&doc); return ESP_ERR_NOT_FOUND; }
    doc.text_pool[used++]=0;
    return lyrics_finalize_document(doc,doc.row_count,word_count,used,out);
}

static esp_err_t lyrics_parse_embedded(char *raw,size_t size,bool id3,bool unsync,bool synced,LyricsDocument *out)
{
    if (!raw || !size || !out || size>LYRICS_FILE_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
    if (!id3) return lyrics_parse_embedded_text(raw,size,out);
    auto *data=reinterpret_cast<uint8_t *>(raw);
    if (unsync) {
        size_t write=0;
        for (size_t i=0;i<size;++i) {
            data[write++]=data[i];
            if (data[i]==0xffU && i+1<size && !data[i+1]) ++i;
        }
        size=write;
    }
    const size_t fixed=synced?6U:4U;
    if (size<fixed || data[0]>3U) return ESP_ERR_INVALID_RESPONSE;
    if (synced && data[4]!=2U) return ESP_ERR_NOT_SUPPORTED; // MPEG-frame timestamps require audio clock metadata
    LyricsId3Codec codec{}; codec.encoding=data[0];
    size_t pos=fixed,bytes=0; const uint8_t *desc=nullptr;
    if (!lyrics_id3_string(data,size,pos,codec.encoding,&desc,&bytes)) return ESP_ERR_INVALID_RESPONSE;
    const esp_err_t ret=lyrics_id3_decode(codec,desc,bytes,[](uint32_t){return ESP_OK;});
    if (ret!=ESP_OK) return ret;
    return synced?lyrics_parse_sylt(data,size,codec,pos,out):lyrics_parse_uslt(data,size,codec,pos,out);
}
