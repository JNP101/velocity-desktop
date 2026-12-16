// Checking a password with PAM, loaded at run time (pam.h)
#include "greeter/pam.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

namespace greeter {

namespace {

// Linux-PAM's ABI (security/_pam_types.h), which has not changed in decades
struct pam_handle_t;
struct PamMessage { int msg_style; const char* msg; };
struct PamResponse { char* resp; int resp_retcode; };
struct PamConv {
    int (*conv)(int n, const PamMessage** msg, PamResponse** resp, void* data);
    void* appdata_ptr;
};
constexpr int kSuccess = 0, kBufErr = 5, kConvErr = 19;
constexpr int kPromptEchoOff = 1, kPromptEchoOn = 2, kErrorMsg = 3, kTextInfo = 4;

using StartFn = int (*)(const char*, const char*, const PamConv*, pam_handle_t**);
using AuthFn = int (*)(pam_handle_t*, int);
using EndFn = int (*)(pam_handle_t*, int);

struct Lib {
    StartFn start = nullptr;
    AuthFn authenticate = nullptr;
    EndFn end = nullptr;
    bool ok = false;
};

const Lib& lib() {
    static Lib l = [] {
        Lib x;
        void* h = dlopen("libpam.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            fprintf(stderr, "[lock] no PAM (libpam.so.0): %s\n", dlerror());
            return x;
        }
        x.start = reinterpret_cast<StartFn>(dlsym(h, "pam_start"));
        x.authenticate = reinterpret_cast<AuthFn>(dlsym(h, "pam_authenticate"));
        x.end = reinterpret_cast<EndFn>(dlsym(h, "pam_end"));
        x.ok = x.start && x.authenticate && x.end;
        return x;
    }();
    return l;
}

struct Talk {
    const std::string* password;
    std::string said;
};

// every question PAM asks is answered with the password (a password, or "Password:" by another name);
// what it tells is kept to be shown
int converse(int n, const PamMessage** msg, PamResponse** resp, void* data) {
    auto* t = static_cast<Talk*>(data);
    if (n <= 0 || n > 32) return kConvErr;
    auto* r = static_cast<PamResponse*>(calloc((size_t)n, sizeof(PamResponse)));
    if (!r) return kBufErr;
    for (int i = 0; i < n; i++) {
        switch (msg[i]->msg_style) {
        case kPromptEchoOff:
        case kPromptEchoOn:
            r[i].resp = strdup(t->password->c_str());   // (PAM frees it, after wiping it)
            if (!r[i].resp) {
                for (int k = 0; k < i; k++) free(r[k].resp);
                free(r);
                return kBufErr;
            }
            break;
        case kErrorMsg:
        case kTextInfo:
            if (msg[i]->msg) t->said = msg[i]->msg;
            break;
        default: break;
        }
    }
    *resp = r;
    return kSuccess;
}

const char* service() {
    if (access("/etc/pam.d/velocity-lock", R_OK) == 0 || access("/usr/lib/pam.d/velocity-lock", R_OK) == 0)
        return "velocity-lock";
    return "login";
}

} // namespace

bool pamCheck(const std::string& user, const std::string& password, std::string* message) {
    const Lib& l = lib();
    if (!l.ok) {
        if (message) *message = "PAM isn't available";
        return false;
    }
    Talk t{&password, {}};
    PamConv conv{converse, &t};
    pam_handle_t* h = nullptr;
    int rc = l.start(service(), user.c_str(), &conv, &h);
    if (rc != kSuccess) {
        if (message) *message = "PAM couldn't start";
        return false;
    }
    rc = l.authenticate(h, 0);
    l.end(h, rc);
    if (message) *message = t.said;
    return rc == kSuccess;
}

} // namespace greeter
