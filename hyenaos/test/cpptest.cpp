#include <cstdio>
#include <string>
#include <vector>
#include <map>
int main() {
    std::vector<std::string> v;
    v.push_back("Hyena"); v.push_back("OS");
    std::map<std::string,int> m; m["x"]=42;
    std::string s;
    for (auto &w : v) s += w + " ";
    printf("CPP: %s| map[x]=%d vec=%zu\n", s.c_str(), m["x"], v.size());
    try { throw 7; } catch (int e) { printf("CPP: exception %d ok\n", e); }
    return 0;
}
