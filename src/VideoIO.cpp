#include "VideoIO.h"

const std::vector<std::string>& StandardModeKeys() {
    static const std::vector<std::string> k = {
        "1080p23.98", "1080p24", "1080p25", "1080p29.97", "1080p30", "1080p50", "1080p59.94", "1080p60",
        "1080i50", "1080i59.94", "1080i60",
        "2160p23.98", "2160p24", "2160p25", "2160p29.97", "2160p30", "2160p50", "2160p59.94", "2160p60"};
    return k;
}

std::string HdEquivalentKey(const std::string& key) {
    if (key.rfind("2160p", 0) == 0) return "1080p" + key.substr(5);
    return key;
}

#ifndef ROTATO_WITH_DECKLINK
std::string EnumerateDeckLink(ConnectorList&) { return ""; }
#endif

#ifndef ROTATO_WITH_AJA
std::string EnumerateAja(ConnectorList&) { return ""; }
int CleanStaleAja() { return 0; }
bool AjaRegistryTest() { return true; }
void AjaLog(const char*) {}
#endif
