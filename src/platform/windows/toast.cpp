// SPDX-License-Identifier: LGPL-3.0-or-later
#include "toast.h"
#include "net/pairing_service.h"
#include "pair_uri.h"
#include "platform/windows/win_utf8.h"
#include "shell_integration.h" // kAppUserModelID

#include <roapi.h>
#include <winstring.h>

#include <windows.data.xml.dom.h>
#include <windows.ui.notifications.h>

#include <string>
#include <utility>
#include <vector>

using namespace ABI::Windows::Data::Xml::Dom;
using namespace ABI::Windows::UI::Notifications;

namespace {

// Minimal RAII for a COM interface pointer (MinGW has no WRL ComPtr).
template <class T> struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() {
        if (p != nullptr) p->Release();
    }
    T** put() { return &p; }
    void** vput() { return reinterpret_cast<void**>(&p); }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

// Minimal RAII for an HSTRING.
struct HStr {
    HSTRING h = nullptr;
    explicit HStr(const std::wstring& s) {
        WindowsCreateString(s.c_str(), static_cast<UINT32>(s.size()), &h);
    }
    HStr(const HStr&) = delete;
    HStr& operator=(const HStr&) = delete;
    ~HStr() {
        if (h != nullptr) WindowsDeleteString(h);
    }
    HSTRING get() const { return h; }
};

// Strip XML 1.0 illegal control characters (0x00-0x08, 0x0B, 0x0C, 0x0E-0x1F, 0xFFFE, 0xFFFF).
std::wstring sanitizeXmlText(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (const wchar_t c : s) {
        const unsigned u = static_cast<unsigned>(c);
        if ((u < 0x20U && c != L'\t' && c != L'\n' && c != L'\r') || u == 0xFFFEU || u == 0xFFFFU) {
            continue;
        }
        out.push_back(c);
    }
    return out;
}

bool appendChild(IXmlNode* parent, IInspectable* childObj) {
    Com<IXmlNode> child;
    Com<IXmlNode> appended;
    return SUCCEEDED(childObj->QueryInterface(__uuidof(IXmlNode), child.vput())) && child &&
           SUCCEEDED(parent->AppendChild(child.p, appended.put()));
}

bool createElement(IXmlDocument* doc, const std::wstring& tag, Com<IXmlElement>& out) {
    HStr hTag(tag);
    return SUCCEEDED(doc->CreateElement(hTag.get(), out.put())) && out;
}

bool setAttr(IXmlElement* elem, const std::wstring& name, const std::wstring& value) {
    HStr hName(name);
    HStr hVal(sanitizeXmlText(value));
    return SUCCEEDED(elem->SetAttribute(hName.get(), hVal.get()));
}

bool appendTextElement(IXmlDocument* doc, IXmlNode* parent, const std::wstring& text) {
    Com<IXmlElement> el;
    Com<IXmlNode> elNode;
    Com<IXmlText> textNode;
    HStr hText(sanitizeXmlText(text));
    return createElement(doc, L"text", el) &&
           SUCCEEDED(el->QueryInterface(__uuidof(IXmlNode), elNode.vput())) && elNode &&
           SUCCEEDED(doc->CreateTextNode(hText.get(), textNode.put())) && textNode &&
           appendChild(elNode.p, textNode.p) && appendChild(parent, el.p);
}

struct ToastAction {
    std::wstring content;
    std::wstring arguments;
};

bool showToastDom(const std::wstring& launchUri, const std::vector<std::wstring>& lines,
                  const std::vector<ToastAction>& actions) {
    Com<IInspectable> inspectable;
    HStr xmlDocClass(L"Windows.Data.Xml.Dom.XmlDocument");
    if (FAILED(RoActivateInstance(xmlDocClass.get(), inspectable.put())) || !inspectable) {
        return false;
    }
    Com<IXmlDocument> xmlDoc;
    Com<IXmlNode> docNode;
    if (FAILED(inspectable->QueryInterface(__uuidof(IXmlDocument), xmlDoc.vput())) || !xmlDoc ||
        FAILED(inspectable->QueryInterface(__uuidof(IXmlNode), docNode.vput())) || !docNode) {
        return false;
    }

    Com<IXmlElement> toastEl, visualEl, bindingEl;
    Com<IXmlNode> toastNode, visualNode, bindingNode;
    if (!createElement(xmlDoc.p, L"toast", toastEl) ||
        !setAttr(toastEl.p, L"activationType", L"protocol") ||
        !setAttr(toastEl.p, L"launch", launchUri) ||
        FAILED(toastEl->QueryInterface(__uuidof(IXmlNode), toastNode.vput())) ||
        !appendChild(docNode.p, toastEl.p) || !createElement(xmlDoc.p, L"visual", visualEl) ||
        FAILED(visualEl->QueryInterface(__uuidof(IXmlNode), visualNode.vput())) ||
        !appendChild(toastNode.p, visualEl.p) || !createElement(xmlDoc.p, L"binding", bindingEl) ||
        !setAttr(bindingEl.p, L"template", L"ToastGeneric") ||
        FAILED(bindingEl->QueryInterface(__uuidof(IXmlNode), bindingNode.vput())) ||
        !appendChild(visualNode.p, bindingEl.p)) {
        return false;
    }
    for (const std::wstring& line : lines) {
        if (!appendTextElement(xmlDoc.p, bindingNode.p, line)) return false;
    }
    if (!actions.empty()) {
        Com<IXmlElement> actionsEl;
        Com<IXmlNode> actionsNode;
        if (!createElement(xmlDoc.p, L"actions", actionsEl) ||
            FAILED(actionsEl->QueryInterface(__uuidof(IXmlNode), actionsNode.vput())) ||
            !appendChild(toastNode.p, actionsEl.p)) {
            return false;
        }
        for (const ToastAction& act : actions) {
            Com<IXmlElement> actEl;
            if (!createElement(xmlDoc.p, L"action", actEl) ||
                !setAttr(actEl.p, L"content", act.content) ||
                !setAttr(actEl.p, L"activationType", L"protocol") ||
                !setAttr(actEl.p, L"arguments", act.arguments) ||
                !appendChild(actionsNode.p, actEl.p)) {
                return false;
            }
        }
    }

    // Notifier for our AUMID (must match the installer shortcut, else toasts drop).
    Com<IToastNotificationManagerStatics> mgr;
    HStr mgrClass(L"Windows.UI.Notifications.ToastNotificationManager");
    if (FAILED(RoGetActivationFactory(mgrClass.get(), __uuidof(IToastNotificationManagerStatics),
                                      mgr.vput())) ||
        !mgr) {
        return false;
    }
    Com<IToastNotifier> notifier;
    HStr aumid(shell_integration::kAppUserModelID);
    if (FAILED(mgr->CreateToastNotifierWithId(aumid.get(), notifier.put())) || !notifier) {
        return false;
    }

    Com<IToastNotificationFactory> factory;
    HStr toastClass(L"Windows.UI.Notifications.ToastNotification");
    if (FAILED(RoGetActivationFactory(toastClass.get(), __uuidof(IToastNotificationFactory),
                                      factory.vput())) ||
        !factory) {
        return false;
    }
    Com<IToastNotification> toast;
    if (FAILED(factory->CreateToastNotification(xmlDoc.p, toast.put())) || !toast) return false;

    return SUCCEEDED(notifier->Show(toast.p));
}

} // namespace

bool showActionablePairToast(const std::string& deviceId, const std::string& deviceName,
                             const std::string& clientIP, const std::string& pin) {
    const std::wstring name =
        satellite::win::utf8ToWide(deviceName.empty() ? std::string("A device") : deviceName);
    const std::wstring ip = satellite::win::utf8ToWide(clientIP);
    const std::wstring wpin = satellite::win::utf8ToWide(pin);
    const std::wstring wid = satellite::win::utf8ToWide(deviceId);

    // Body shows the PIN so the operator confirms it by sight before accepting.
    return showToastDom(
        L"satellite-pair:open/" + wid,
        {L"Pairing request", name + L" (" + ip + L") wants to pair. PIN on the device: " + wpin},
        {{L"Accept", L"satellite-pair:accept/" + wid},
         {L"Decline", L"satellite-pair:decline/" + wid}});
}

bool showActionableUpdateToast(const std::string& version) {
    const std::wstring wver = satellite::win::utf8ToWide(version);
    return showToastDom(
        L"satellite-pair:settings",
        {L"Satellite update ready",
         L"Version " + wver + L" is available. Open Settings to download and install."},
        {{L"Open Settings", L"satellite-pair:settings"}});
}

bool showScreenToast(const std::string& sentence) {
    return showToastDom(L"satellite-pair:open", {satellite::win::utf8ToWide(sentence)}, {});
}

void registerPairProtocol() {
    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) return;

    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\satellite-pair", 0, nullptr, 0,
                        KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    const wchar_t* desc = L"URL:Satellite Pairing";
    RegSetValueExW(key, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(desc),
                   static_cast<DWORD>((wcslen(desc) + 1) * sizeof(wchar_t)));
    // The empty "URL Protocol" value is what marks the key as a URL scheme.
    RegSetValueExW(key, L"URL Protocol", 0, REG_SZ, reinterpret_cast<const BYTE*>(L""),
                   sizeof(wchar_t));

    HKEY cmdKey = nullptr;
    if (RegCreateKeyExW(key, L"shell\\open\\command", 0, nullptr, 0, KEY_WRITE, nullptr, &cmdKey,
                        nullptr) == ERROR_SUCCESS) {
        const std::wstring cmd = L"\"" + std::wstring(exePath) + L"\" \"%1\"";
        RegSetValueExW(cmdKey, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                       static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(cmdKey);
    }
    RegCloseKey(key);
}

void handlePairProtocolUri(const std::string& uri, const PairUriCallbacks& callbacks) {
    using satellite::win::PairUriAction;
    const satellite::win::ParsedPairUri parsed = satellite::win::parsePairProtocolUri(uri);
    switch (parsed.action) {
    case PairUriAction::Invalid:
        return;
    case PairUriAction::Open:
        if (callbacks.onOpenPairing) callbacks.onOpenPairing(parsed.deviceId);
        return;
    case PairUriAction::OpenSettings:
        if (callbacks.onOpenSettings) callbacks.onOpenSettings();
        return;
    case PairUriAction::Accept:
        if (!confirmPairing(parsed.deviceId)) {
            shell_integration::showToast("Pairing not completed",
                                         "That request expired before you accepted it. Ask the "
                                         "device to tap Pair again.");
        }
        return;
    case PairUriAction::Decline:
        declinePairing(parsed.deviceId);
        return;
    }
}
