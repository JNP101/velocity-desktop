#pragma once
// Checking a password with PAM, for the lock screen (velocity-greeter --lock). libpam is loaded when it
// is first needed (dlopen "libpam.so.0", which every Linux system with PAM has), so building needs no PAM
// headers. The PAM service is velocity-lock when /etc/pam.d (or /usr/lib/pam.d) has it, else login.
#include <string>

namespace greeter {

// whether `password` is `user`'s: pam_authenticate with it as the answer to PAM's questions. Blocks (PAM
// waits a little after a wrong one): call it off the main thread. `message`: what PAM said, if anything.
bool pamCheck(const std::string& user, const std::string& password, std::string* message);

} // namespace greeter
