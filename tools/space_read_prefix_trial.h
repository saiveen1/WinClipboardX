#pragma once
// Included only by the opt-in probe, inside its anonymous namespace.
// Both arms pay for the real MATCH/path lookup, ID mapping and residual scan.
void prefixTrial(Database& db, Codec& codec, const std::vector<Row>& rows, size_t history,
                 const std::unordered_map<long long,size_t>& ids) {
    using Set = std::vector<unsigned char>;
    HotTrigrams hot;
    { struct Text {std::wstring text;};
      std::vector<Text> cases{{std::wstring(L"xABC\0xyz",8)},{L"a-bc"},{L"ABC"},{L"123"}};
      hot.build(cases,cases.size());int s=hot.slot(L"aBc");check(s>=0 && hot.has(s,0) && !hot.has(s,1) && hot.has(s,2));
      check(hot.slot(L"xyz")==-1 && hot.slot(L"12")==-1 && hot.slot(L"-bc")==-1 && hot.slot(L"123")>=0);
    }
    hot=HotTrigrams{};const auto build=Clock::now();hot.build(rows,history);
    std::cout<<Json{{"phase","hot_index"},{"bytes",hot.encodedBytes()},{"slots",hot.selected},
        {"prefix_covered",hot.slot(L"con")>=0},{"build_ms",std::chrono::duration<double,std::milli>(Clock::now()-build).count()}}.dump()<<std::endl;
    struct Found { Set text; std::vector<long long> rest; size_t indexed=0, decoded=0; };
    const auto run = [&](const std::wstring& term, bool b, const Found* prior) {
        const std::wstring like=L"%"+term+L"%";
        Found result{Set(history),{}};
        auto index=db.Prepare(L"SELECT h.id FROM history_fts CROSS JOIN history_items h ON h.id=history_fts.rowid "
            L"WHERE history_fts MATCH ?1 AND h.item_kind='text' UNION SELECT id FROM history_items "
            L"WHERE (image_rel_path IS NOT NULL OR thumb_rel_path IS NOT NULL) AND (image_rel_path LIKE ?2 OR thumb_rel_path LIKE ?2) ORDER BY 1");
        index.Bind(1,term+L"*");index.Bind(2,like);
        while(index.Step()) {auto id=index.ColumnInt64(0);auto it=ids.find(id);
            if(it==ids.end())result.rest.push_back(id);else result.text[it->second]=1;
            ++result.indexed;
        }
        const int exact=hot.slot(term);
        for(size_t i=0;i<history;++i) {
            if(result.text[i] || (prior && !prior->text[i]))continue;
            if(exact>=0){result.text[i]=hot.has(exact,i);continue;}
            size_t n=0;result.text[i]=b?rows[i].packed.contains(codec,term,n):Packed::matches(rows[i].text,term);
            result.decoded+=n;
        }
        return result;
    };
    auto oracle=[&](const std::wstring& term) {
        Found f{Set(history),{}};
        auto q=db.Prepare(L"SELECT id FROM history_items WHERE (item_kind='text' AND (id IN "
            L"(SELECT rowid FROM history_fts WHERE history_fts MATCH ?1) OR coalesce(text_content,'') LIKE ?2)) "
            L"OR image_rel_path LIKE ?2 OR thumb_rel_path LIKE ?2 ORDER BY id");
        q.Bind(1,term+L"*");q.Bind(2,L"%"+term+L"%");while(q.Step()){auto id=q.ColumnInt64(0);auto i=ids.find(id);
            if(i==ids.end())f.rest.push_back(id);else f.text[i->second]=1;
        }return f;
    };
    auto count=[](const Found& f){return size_t(std::count(f.text.begin(),f.text.end(),1))+f.rest.size();};
    auto same=[](const Found& a,const Found& b){return a.text==b.text && a.rest==b.rest;};
    const std::wstring pre=L"con",suf=L"connect";auto rp=oracle(pre),rs=oracle(suf);
    auto a=run(pre,false,nullptr),b=run(pre,true,nullptr);check(same(a,rp)&&same(b,rp));
    auto as=run(suf,false,&a),bs=run(suf,true,&b);check(same(as,rs)&&same(bs,rs));
    std::cout<<Json{{"phase","fts_verified"},{"prefix_matches",count(rp)},{"prefix_index",b.indexed},
        {"prefix_decodes",b.decoded},{"suffix_matches",count(rs)},{"suffix_index",bs.indexed},
        {"suffix_decodes",bs.decoded}}.dump()<<std::endl;
    compare("fts_prefix",[&](bool packed){return count(run(pre,packed,nullptr));});
    compare("fts_suffix_reuse",[&](bool packed){return count(run(suf,packed,packed?&b:&a));});
    compare("fts_both_keys",[&](bool packed){auto first=run(pre,packed,nullptr);return count(first)+count(run(suf,packed,&first));});
}
