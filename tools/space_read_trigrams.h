#pragma once
// Probe-only column bitmaps, indexed by a collision-free base-36 key. Stable
// slots would be persisted per segment; no query strings are used to fit them.
namespace space_read {
struct HotTrigrams {
    static constexpr int alphabet=36, universe=alphabet*alphabet*alphabet, limit=512;
    std::vector<int16_t> slots=std::vector<int16_t>(universe,-1);
    std::vector<uint64_t> bits;
    size_t words=0, selected=0;
    static int digit(wchar_t c) {
        c=Packed::fold(c);
        return c>=L'a'&&c<=L'z'?int(c-L'a'):c>=L'0'&&c<=L'9'?26+int(c-L'0'):-1;
    }
    template<class F> static void visit(std::wstring_view text,F f) {
        int n=0,key=0;
        for(auto c:text){if(!c)break; // The fixed SQLite LIKE patterns terminate at embedded NUL.
            int d=digit(c);if(d<0){n=key=0;continue;}
            key=(key%(alphabet*alphabet))*alphabet+d;if(n<3)++n;if(n==3)f(key);
        }
    }
    template<class Rows> void build(const Rows& rows,size_t history) {
        std::fill(slots.begin(),slots.end(),int16_t(-1));
        std::vector<size_t> freq(universe),last(universe,history);
        for(size_t i=0;i<history;++i)visit(rows[i].text,[&](int k){if(last[k]!=i){last[k]=i;++freq[k];}});
        std::vector<int> keys;for(int i=0;i<universe;++i)if(freq[i])keys.push_back(i);
        selected=(std::min)(size_t(limit),keys.size());words=(history+63)/64;
        std::partial_sort(keys.begin(),keys.begin()+selected,keys.end(),[&](int a,int b){return freq[a]!=freq[b]?freq[a]>freq[b]:a<b;});
        for(size_t s=0;s<selected;++s)slots[keys[s]]=static_cast<int16_t>(s);
        bits.assign(selected*words,0);
        for(size_t i=0;i<history;++i)visit(rows[i].text,[&](int k){int s=slots[k];if(s>=0)bits[size_t(s)*words+i/64]|=uint64_t(1)<<(i%64);});
    }
    int slot(std::wstring_view trigram) const {
        if(trigram.size()!=3)return -1;
        int k=0;for(auto c:trigram){int d=digit(c);if(d<0)return -1;k=k*alphabet+d;}return slots[k];
    }
    bool has(int s,size_t row)const{return (bits[size_t(s)*words+row/64]>>(row%64))&1;}
    size_t encodedBytes()const{return slots.size()*sizeof(int16_t)+bits.size()*sizeof(uint64_t)+16;}
};
}
