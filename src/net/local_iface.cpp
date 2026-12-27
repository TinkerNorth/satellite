// SPDX-License-Identifier: LGPL-3.0-or-later
#include "local_iface.h"

#include "net/net_compat.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#include <iphlpapi.h>
#include <ipifcons.h>
#include <netfw.h>
#include <netlistmgr.h>
#include <oleauto.h>
#include <shellapi.h>
#endif

#ifndef _WIN32
#include <ifaddrs.h>
#include <net/if.h>
#include <unistd.h>
#ifdef __APPLE__
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <net/if_dl.h>
#elif defined(__linux__)
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <linux/if_packet.h>
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif
#endif

static std::string toLowerAscii(const std::string& s) {
    std::string r = s;
    for (char& c : r) {
        if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
    }
    return r;
}

static std::string formatMacBytes(const uint8_t bytes[6]) {
    bool allZero = true;
    for (int i = 0; i < 6; ++i) {
        if (bytes[i] != 0U) {
            allZero = false;
            break;
        }
    }
    if (allZero) return {};
    char buf[18] = {};
    (void)std::snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", bytes[0], bytes[1],
                        bytes[2], bytes[3], bytes[4], bytes[5]);
    return buf;
}

static bool nameLooksVirtual(const std::string& name) {
    const std::string n = toLowerAscii(name);
    static const char* kMarkers[] = {
        "virtual",  "hyper-v",   "vethernet", "veth",      "vmware", "virtualbox",
        "vbox",     "tap",       "tun",       "wireguard", "wg",     "tailscale",
        "nordlynx", "openvpn",   "vpn",       "loopback",  "pseudo", "wsl",
        "docker",   "bluetooth", "virbr",     "vmnet",     "ppp",    "wan miniport"};
    for (const char* m : kMarkers) {
        if (n.find(m) != std::string::npos) { return true; }
    }
    return false;
}

#ifdef _WIN32
static std::string wideToUtf8(const wchar_t* w) {
    if (w == nullptr) { return {}; }
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) { return {}; }
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], n, nullptr, nullptr);
    out.resize(static_cast<size_t>(n - 1));
    return out;
}

static std::string toUpperAscii(const std::string& s) {
    std::string r = s;
    for (char& c : r) {
        if (c >= 'a' && c <= 'z') { c = static_cast<char>(c - 'a' + 'A'); }
    }
    return r;
}

static std::string guidToUpper(const GUID& g) {
    wchar_t buf[64] = {};
    if (StringFromGUID2(g, buf, 64) <= 0) { return {}; }
    return toUpperAscii(wideToUtf8(buf));
}

static const char* categoryName(NLM_NETWORK_CATEGORY cat) {
    switch (cat) {
    case NLM_NETWORK_CATEGORY_PUBLIC:
        return "public";
    case NLM_NETWORK_CATEGORY_PRIVATE:
        return "private";
    case NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED:
        return "domain";
    }
    return "unknown";
}

struct ComScope {
    bool inited = false;
    ComScope() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        inited = (hr == S_OK || hr == S_FALSE);
    }
    ~ComScope() {
        if (inited) { CoUninitialize(); }
    }
};

static std::map<std::string, std::string> nlmCategoriesByAdapter() {
    std::map<std::string, std::string> out;
    ComScope com;
    INetworkListManager* mgr = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(NetworkListManager), nullptr, CLSCTX_ALL,
                                __uuidof(INetworkListManager), reinterpret_cast<void**>(&mgr))) ||
        mgr == nullptr) {
        return out;
    }
    IEnumNetworkConnections* conns = nullptr;
    if (SUCCEEDED(mgr->GetNetworkConnections(&conns)) && conns != nullptr) {
        INetworkConnection* conn = nullptr;
        ULONG got = 0;
        while (conns->Next(1, &conn, &got) == S_OK && got == 1 && conn != nullptr) {
            GUID adapterId = {};
            INetwork* net = nullptr;
            if (SUCCEEDED(conn->GetAdapterId(&adapterId)) && SUCCEEDED(conn->GetNetwork(&net)) &&
                net != nullptr) {
                NLM_NETWORK_CATEGORY cat = NLM_NETWORK_CATEGORY_PUBLIC;
                if (SUCCEEDED(net->GetCategory(&cat))) {
                    std::string key = guidToUpper(adapterId);
                    if (!key.empty()) { out[key] = categoryName(cat); }
                }
            }
            if (net != nullptr) { net->Release(); }
            conn->Release();
            conn = nullptr;
        }
        conns->Release();
    }
    mgr->Release();
    return out;
}

// GetAdaptersAddresses' table, re-sized once when the first guess is short;
// empty when the call fails.
static std::vector<unsigned char> adapterAddresses() {
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 15000;
    std::vector<unsigned char> buffer(size);
    ULONG ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                     reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                   reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }
    if (ret != NO_ERROR) buffer.clear();
    return buffer;
}

// The adapter's first IPv4 unicast address, or empty.
static std::string firstIpv4Of(const IP_ADAPTER_ADDRESSES* a) {
    for (const IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
        if (u->Address.lpSockaddr == nullptr || u->Address.lpSockaddr->sa_family != AF_INET) {
            continue;
        }
        const auto* sa = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
        char buf[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf)) != nullptr) return buf;
    }
    return "";
}

// What the dashboard shows for one adapter. Physical means a wired or Wi-Fi
// interface type whose names do not read as a virtual one.
static LocalInterface interfaceFor(const IP_ADAPTER_ADDRESSES* a, const std::string& ip) {
    LocalInterface f;
    f.name = wideToUtf8(a->FriendlyName);
    if (f.name.empty()) f.name = (a->AdapterName != nullptr) ? a->AdapterName : "";
    f.ipv4 = ip;
    if (a->PhysicalAddressLength == 6U) { f.mac = formatMacBytes(a->PhysicalAddress); }
    f.privateIp = isPrivateIPv4(ip);
    const bool typePhysical =
        (a->IfType == IF_TYPE_ETHERNET_CSMACD || a->IfType == IF_TYPE_IEEE80211);
    const bool looksVirt = nameLooksVirtual(f.name) || nameLooksVirtual(wideToUtf8(a->Description));
    f.physical = typePhysical && !looksVirt;
    return f;
}

std::vector<LocalInterface> enumerateInterfaces(bool withCategory) {
    std::vector<LocalInterface> result;
    std::vector<std::string> guids;
    const std::vector<unsigned char> buffer = adapterAddresses();
    if (buffer.empty()) return result;

    for (const auto* a = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); a != nullptr;
         a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        const std::string ip = firstIpv4Of(a);
        if (ip.empty()) continue;
        result.push_back(interfaceFor(a, ip));
        guids.push_back((a->AdapterName != nullptr) ? toUpperAscii(a->AdapterName) : std::string());
    }

    if (withCategory) {
        const std::map<std::string, std::string> cats = nlmCategoriesByAdapter();
        for (size_t i = 0; i < result.size(); ++i) {
            const auto it = cats.find(guids[i]);
            if (it != cats.end()) result[i].category = it->second;
        }
    }
    return result;
}

bool allowPublicFirewall() {
    ComScope com;
    const wchar_t* params =
        L"/c netsh advfirewall firewall set rule name=\"Satellite mDNS\" new "
        L"profile=domain,private,public"
        L" & netsh advfirewall firewall set rule name=\"Satellite UDP\" new "
        L"profile=domain,private,public"
        L" & netsh advfirewall firewall set rule name=\"Satellite Screen\" new "
        L"profile=domain,private,public"
        L" & netsh advfirewall firewall set rule name=\"Satellite Pairing\" new "
        L"profile=domain,private,public"
        L" & netsh advfirewall firewall set rule name=\"Satellite Discovery\" new "
        L"profile=domain,private,public"
        L" & netsh advfirewall firewall set rule name=\"Satellite Client TLS\" new "
        L"profile=domain,private,public";
    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = L"cmd.exe";
    sei.lpParameters = params;
    sei.nShow = SW_HIDE;
    if (ShellExecuteExW(&sei) == 0) { return false; }
    if (sei.hProcess != nullptr) {
        WaitForSingleObject(sei.hProcess, 15000);
        CloseHandle(sei.hProcess);
    }
    return true;
}

static std::wstring lowerWide(const wchar_t* w) {
    std::wstring s = (w != nullptr) ? w : L"";
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') { c = static_cast<wchar_t>(c - L'A' + L'a'); }
    }
    return s;
}

// An enabled inbound allow rule for `self` folds its profiles into the mask.
static void noteSelfInboundRule(INetFwRule* rule, const std::wstring& self, uint32_t& ruleMask,
                                bool& haveRule) {
    NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_IN;
    NET_FW_ACTION action = NET_FW_ACTION_BLOCK;
    VARIANT_BOOL enabled = VARIANT_FALSE;
    BSTR app = nullptr;
    const bool inbound = SUCCEEDED(rule->get_Direction(&dir)) && dir == NET_FW_RULE_DIR_IN;
    const bool allows = SUCCEEDED(rule->get_Action(&action)) && action == NET_FW_ACTION_ALLOW;
    const bool on = SUCCEEDED(rule->get_Enabled(&enabled)) && enabled == VARIANT_TRUE;
    const bool named = SUCCEEDED(rule->get_ApplicationName(&app)) && app != nullptr;
    if (inbound && allows && on && named && lowerWide(app) == self) {
        haveRule = true;
        long profiles = 0;
        if (SUCCEEDED(rule->get_Profiles(&profiles))) ruleMask |= static_cast<uint32_t>(profiles);
    }
    if (app != nullptr) SysFreeString(app);
}

// Every rule the policy holds, shown to noteSelfInboundRule. False when the
// enumeration could not be reached at all, which the caller reports as
// unsupported rather than as "no rule".
static bool scanRulesForSelf(INetFwPolicy2* policy, const std::wstring& self, uint32_t& ruleMask,
                             bool& haveRule) {
    INetFwRules* rules = nullptr;
    if (FAILED(policy->get_Rules(&rules)) || rules == nullptr) return false;
    IUnknown* unk = nullptr;
    if (FAILED(rules->get__NewEnum(&unk)) || unk == nullptr) {
        rules->Release();
        return false;
    }
    IEnumVARIANT* en = nullptr;
    const bool haveEnum =
        SUCCEEDED(unk->QueryInterface(__uuidof(IEnumVARIANT), reinterpret_cast<void**>(&en))) &&
        en != nullptr;
    if (haveEnum) {
        VARIANT v;
        VariantInit(&v);
        ULONG got = 0;
        while (en->Next(1, &v, &got) == S_OK && got == 1) {
            if (v.vt == VT_DISPATCH && v.pdispVal != nullptr) {
                INetFwRule* rule = nullptr;
                if (SUCCEEDED(v.pdispVal->QueryInterface(__uuidof(INetFwRule),
                                                         reinterpret_cast<void**>(&rule))) &&
                    rule != nullptr) {
                    noteSelfInboundRule(rule, self, ruleMask, haveRule);
                    rule->Release();
                }
            }
            VariantClear(&v);
            VariantInit(&v);
            got = 0;
        }
        en->Release();
    }
    unk->Release();
    rules->Release();
    return haveEnum;
}

bool selfInboundFirewallRules(uint32_t& ruleMask, bool& haveRule) {
    ruleMask = 0U;
    haveRule = false;

    wchar_t exe[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    const std::wstring self = lowerWide(exe);

    ComScope com;
    INetFwPolicy2* policy = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER,
                                __uuidof(INetFwPolicy2), reinterpret_cast<void**>(&policy))) ||
        policy == nullptr) {
        return false;
    }
    const bool queried = scanRulesForSelf(policy, self, ruleMask, haveRule);
    policy->Release();
    return queried;
}
#endif

#ifndef _WIN32
std::vector<LocalInterface> enumerateInterfaces(bool) {
    std::vector<LocalInterface> result;
    std::map<std::string, std::string> macByName;
    struct ifaddrs* addrs = nullptr;
    if (getifaddrs(&addrs) != 0) { return result; }
    for (struct ifaddrs* a = addrs; a != nullptr; a = a->ifa_next) {
        if (a->ifa_addr == nullptr || a->ifa_name == nullptr) continue;
#ifdef __APPLE__
        if (a->ifa_addr->sa_family == AF_LINK) {
            const auto* sdl = reinterpret_cast<const sockaddr_dl*>(a->ifa_addr);
            if (sdl->sdl_alen == 6U) {
                const auto* ll = reinterpret_cast<const uint8_t*>(LLADDR(sdl));
                const std::string mac = formatMacBytes(ll);
                if (!mac.empty()) macByName[a->ifa_name] = mac;
            }
        }
#elif defined(__linux__)
        if (a->ifa_addr->sa_family == AF_PACKET) {
            const auto* sll = reinterpret_cast<const sockaddr_ll*>(a->ifa_addr);
            if (sll->sll_halen == 6U) {
                const std::string mac = formatMacBytes(sll->sll_addr);
                if (!mac.empty()) macByName[a->ifa_name] = mac;
            }
        }
#endif
    }
    for (struct ifaddrs* a = addrs; a != nullptr; a = a->ifa_next) {
        if (a->ifa_addr == nullptr || a->ifa_addr->sa_family != AF_INET) { continue; }
        if ((a->ifa_flags & IFF_UP) == 0 || (a->ifa_flags & IFF_LOOPBACK) != 0) { continue; }
        auto* sa = reinterpret_cast<sockaddr_in*>(a->ifa_addr);
        char buf[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf)) == nullptr) { continue; }
        LocalInterface f;
        f.name = (a->ifa_name != nullptr) ? a->ifa_name : "";
        f.ipv4 = buf;
        const auto macIt = macByName.find(f.name);
        if (macIt != macByName.end()) f.mac = macIt->second;
#ifdef __linux__
        if (f.mac.empty() && !f.name.empty()) {
            std::ifstream mf("/sys/class/net/" + f.name + "/address");
            std::string raw;
            if (std::getline(mf, raw) && raw.size() == 17U && raw != "00:00:00:00:00:00") {
                for (char& ch : raw) {
                    if (ch >= 'a' && ch <= 'f') ch = static_cast<char>(ch - 'a' + 'A');
                }
                f.mac = raw;
            }
        }
#endif
        f.privateIp = isPrivateIPv4(f.ipv4);
        f.physical = !nameLooksVirtual(f.name);
        result.push_back(f);
    }
    freeifaddrs(addrs);
    return result;
}

bool allowPublicFirewall() { return false; }

bool selfInboundFirewallRules(uint32_t&, bool&) { return false; }
#endif

bool resolveBoundIPv4(const std::string& selectedName, uint32_t& ipv4NetworkOrder) {
    std::vector<LocalInterface> ifaces = enumerateInterfaces(false);
    int idx = chooseInterface(ifaces, selectedName);
    if (idx < 0) { return false; }
    in_addr addr = {};
    if (inet_pton(AF_INET, ifaces[static_cast<size_t>(idx)].ipv4.c_str(), &addr) != 1) {
        return false;
    }
    ipv4NetworkOrder = addr.s_addr;
    return ipv4NetworkOrder != 0;
}

std::string primaryMacAddress(const std::string& selectedName,
                              std::vector<std::string>* outAllMacs) {
    const std::vector<LocalInterface> ifaces = enumerateInterfaces(false);
    if (outAllMacs != nullptr) {
        outAllMacs->clear();
        for (const LocalInterface& f : ifaces) {
            if (f.mac.empty()) continue;
            if (std::find(outAllMacs->begin(), outAllMacs->end(), f.mac) == outAllMacs->end()) {
                outAllMacs->push_back(f.mac);
            }
        }
    }
    const int idx = chooseInterface(ifaces, selectedName);
    if (idx >= 0 && !ifaces[static_cast<size_t>(idx)].mac.empty()) {
        return ifaces[static_cast<size_t>(idx)].mac;
    }
    for (const LocalInterface& f : ifaces) {
        if (f.physical && !f.mac.empty()) return f.mac;
    }
    for (const LocalInterface& f : ifaces) {
        if (!f.mac.empty()) return f.mac;
    }
    return {};
}

std::string compactMacHex(const std::string& macColon) {
    std::string out;
    out.reserve(12);
    for (char c : macColon) {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')) {
            out.push_back(c);
        } else if (c >= 'a' && c <= 'f') {
            out.push_back(static_cast<char>(c - 'a' + 'A'));
        }
    }
    return out.size() == 12U ? out : std::string{};
}

bool triggerSystemSleep() {
#ifdef _WIN32
    using SetSuspendStateFn = BOOLEAN(WINAPI*)(BOOLEAN, BOOLEAN, BOOLEAN);
    HMODULE mod = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (mod == nullptr) return false;
    const FARPROC proc = GetProcAddress(mod, "SetSuspendState");
    SetSuspendStateFn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(proc));
    std::memcpy(&fn, &proc, sizeof(fn));
    const bool ok = fn != nullptr && fn(FALSE, FALSE, FALSE) != FALSE;
    FreeLibrary(mod);
    return ok;
#elif defined(__APPLE__)
    const io_connect_t port = IOPMFindPowerManagement(MACH_PORT_NULL);
    if (port == IO_OBJECT_NULL) return false;
    const IOReturn kr = IOPMSleepSystem(port);
    IOServiceClose(port);
    return kr == kIOReturnSuccess;
#elif defined(__linux__)
    posix_spawn_file_actions_t actions{};
    if (posix_spawn_file_actions_init(&actions) != 0) return false;
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    char prog[] = "systemctl";
    char arg1[] = "suspend";
    char* const argv[] = {prog, arg1, nullptr};
    pid_t pid = 0;
    const int rc = ::posix_spawnp(&pid, prog, &actions, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) return false;
    int status = 0;
    pid_t waited = -1;
    do { waited = ::waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    return waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#else
    return false;
#endif
}
