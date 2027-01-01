/*
Copyright (C) 2026 CantorAI Inc. and The XLang Foundation
Licensed under the Apache License, Version 2.0
*/
#pragma once
#include <windows.h>
#include <aclapi.h>

namespace xlang3::ipc {
// An installed server and its interactive clients may be in different
// Windows sessions. A global name is discoverable by other users, so limit
// access to the account that actually launched the service.
class ServerOwnerAcl {
  SECURITY_ATTRIBUTES attributes_{};
  SECURITY_DESCRIPTOR descriptor_{};
  alignas(TOKEN_USER) BYTE user_[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  alignas(ACL) BYTE acl_[sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE]{};
  bool enabled_;

 public:
  explicit ServerOwnerAcl(bool enabled) : enabled_(enabled) {
    if (!enabled) return;
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return;
    DWORD length = 0;
    const auto ok = GetTokenInformation(token, TokenUser, user_, sizeof(user_), &length);
    CloseHandle(token);
    if (!ok) return;
    auto sid = reinterpret_cast<TOKEN_USER*>(user_)->User.Sid;
    auto acl = reinterpret_cast<ACL*>(acl_);
    if (!InitializeSecurityDescriptor(&descriptor_, SECURITY_DESCRIPTOR_REVISION) ||
        !InitializeAcl(acl, sizeof(acl_), ACL_REVISION) ||
        !AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, sid) ||
        !SetSecurityDescriptorOwner(&descriptor_, sid, FALSE) ||
        !SetSecurityDescriptorDacl(&descriptor_, TRUE, acl, FALSE)) return;
    attributes_ = {sizeof(SECURITY_ATTRIBUTES), &descriptor_, FALSE};
  }
  ServerOwnerAcl(const ServerOwnerAcl&) = delete;
  ServerOwnerAcl& operator=(const ServerOwnerAcl&) = delete;
  bool ready() const { return !enabled_ || attributes_.lpSecurityDescriptor; }
  SECURITY_ATTRIBUTES* get() { return enabled_ ? &attributes_ : nullptr; }

  // Create* can return a pre-existing object and ignore the supplied DACL.
  bool accepts(HANDLE object) const {
    if (!object || !ready()) return false;
    if (!enabled_) return true;
    PSID owner = nullptr;
    PACL acl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetSecurityInfo(object, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION |
                        DACL_SECURITY_INFORMATION, &owner, nullptr, &acl, nullptr,
                        &descriptor) != ERROR_SUCCESS) return false;
    const auto user = reinterpret_cast<const TOKEN_USER*>(user_)->User.Sid;
    void* entry = nullptr;
    const bool valid = owner && EqualSid(owner, user) && acl && acl->AceCount == 1 &&
        GetAce(acl, 0, &entry) && static_cast<ACE_HEADER*>(entry)->AceType == ACCESS_ALLOWED_ACE_TYPE &&
        EqualSid(&static_cast<ACCESS_ALLOWED_ACE*>(entry)->SidStart, user);
    LocalFree(descriptor);
    return valid;
  }
};
}  // namespace xlang3::ipc
