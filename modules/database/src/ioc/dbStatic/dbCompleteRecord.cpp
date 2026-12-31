/*************************************************************************\
* Copyright (c) 2022 Michael Davidsaver
* SPDX-License-Identifier: EPICS
* EPICS Base is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

#include <algorithm>
#include <exception>
#include <vector>

#include <string.h>
#include <stdlib.h>

#include <epicsStdio.h>
#include <dbAccess.h>
#include "dbStaticPvt.h"

namespace {

// immutable C string slice.  (avoid allocating many temporary std::string)
class CStr {
    const char* p;
    size_t l;
public:
    CStr() :p(NULL), l(0u) {}
    CStr(const CStr& o) :p(o.p), l(o.l) {}
    explicit CStr(const char* p) :p(p), l(p ? strlen(p) : 0u) {}
    CStr(const char* p, size_t n) :p(p), l(n) {}

    CStr& operator=(const CStr& o) {
        p = o.p;
        l = o.l;
        return *this;
    }

    bool operator==(const CStr& o) const {
        return l==o.l && (p==o.p || memcmp(p, o.p, l)==0);
    }
    bool operator!=(const CStr& o) const {
        return !(*this==o);
    }
    bool operator<(const CStr& o) const {
        size_t pl = std::min(l, o.l);
        int cmp = memcmp(p, o.p, pl);
        return cmp<0 || (cmp==0 && l < o.l);
    }

    bool empty() const { return !l; }
    size_t size() const { return l; }

    bool prefixOf(const CStr& full) const {
        return full.l >= l && memcmp(full.p, p, l)==0;
    }

    CStr commonPrefix(const CStr& o, size_t startFrom=0u) const {
        size_t n, N;
        for(n=startFrom, N=std::min(l, o.l); n<N; n++) {
            if(p[n]!=o.p[n])
                break;
        }
        return CStr(p, n);
    }

    void chop_at_first_of(const char* sep, size_t startFrom=0u) {
        size_t n;
        for(n=startFrom; n<l; n++) {
            char c = p[n];
            for(const char *s = sep; *s; s++) {
                if(c == *s) {
                    l = n+1u; // include trailing separator
                    return;
                }
            }
        }
    }

    // copy of 'head' followed by this string
    char* dup(const CStr& head = CStr()) const {
        char* ret = (char*)malloc(head.l+l+1u);
        if(ret) {
            if(head.l)
                memcpy(ret, head.p, head.l);
            memcpy(ret+head.l, p, l);
            ret[head.l+l] = '\0';
        }
        return ret;
    }
};

// calls dbFinishEntry() on every return path, including exceptions
struct DBEntryGuard {
    DBENTRY ent;
    explicit DBEntryGuard(DBBASE *pdbbase) { dbInitEntry(pdbbase, &ent); }
    ~DBEntryGuard() { dbFinishEntry(&ent); }
private:
    DBEntryGuard(const DBEntryGuard&);
    DBEntryGuard& operator=(const DBEntryGuard&);
};

typedef std::vector<CStr> matches_t;

// collect 'name' if it starts with 'word', narrowing the longest common prefix
void addMatch(const CStr& word, const CStr& name, CStr& prefix, matches_t& matches)
{
    if(!word.prefixOf(name))
        return;

    if(matches.empty()) {
        prefix = name;
    } else {
        prefix = prefix.commonPrefix(name, word.size());
    }
    matches.push_back(name);
}

} // namespace

char** dbCompleteRecord(const char *cword)
{
    // The completion hook is installed before main() runs, while pdbbase
    // stays NULL until the first dbLoadDatabase.
    if(!cword || !pdbbase)
        return NULL;

    // Record names may not contain '.', so a '.' starts a field name.
    const char *dot = strchr(cword, '.');
    const CStr lead(cword, dot ? size_t(dot+1-cword) : 0u); // "record." or empty
    const CStr word(dot ? dot+1 : cword);                    // text to complete

    // never let an exception (eg. std::bad_alloc) escape into readline (C code)
    try {
        DBEntryGuard guard(pdbbase);
        DBENTRY *pent = &guard.ent;

        CStr prefix;    // longest common prefix of all matches
        matches_t matches;

        if(dot) {
            // finds the record (or alias) named by the text before the '.'
            const char *pname = cword;
            if(dbFindRecordPart(pent, &pname))
                return NULL;

            for(long status = dbFirstField(pent, 0); !status; status = dbNextField(pent, 0))
                addMatch(word, CStr(pent->pflddes->name), prefix, matches);

        } else {
            for(long status = dbFirstRecordType(pent); !status; status = dbNextRecordType(pent)) {
                for(long rstatus = dbFirstRecord(pent); !rstatus; rstatus = dbNextRecord(pent))
                    addMatch(word, CStr(pent->precnode->recordname), prefix, matches);
            }

            // suggest record names only up to the next separator after
            // the common prefix
            for(matches_t::iterator it(matches.begin()), end(matches.end()); it!=end; ++it)
                it->chop_at_first_of(":<>{}-", prefix.size());
        }

        if(matches.empty())
            return NULL;

        std::sort(matches.begin(), matches.end());
        matches.erase(std::unique(matches.begin(), matches.end()), matches.end());

        // readline format: substitution text, the alternatives, then NULL.
        // readline treats a single alternative equal to the substitution
        // as a unique, complete match.
        const size_t nret = matches.size() + 2u;
        char** ret = (char**)malloc(sizeof(*ret)*nret);
        if(!ret)
            return NULL;

        // NULL fill so that a partial result can be released on failure
        for(size_t i=0u; i<nret; i++)
            ret[i] = NULL;

        bool ok = (ret[0] = prefix.dup(lead)) != NULL;
        for(size_t i=0u; ok && i<matches.size(); i++)
            ok = (ret[i+1u] = matches[i].dup(lead)) != NULL;

        if(!ok) {
            // out of memory: release everything rather than return a
            // truncated list which would leak the entries after the NULL
            for(size_t i=0u; i<nret; i++)
                free(ret[i]);
            free(ret);
            return NULL;
        }

        return ret;

    } catch(std::exception& e) {
        fprintf(stderr, "dbCompleteRecord error: %s\n", e.what());
        return NULL;
    }
}
