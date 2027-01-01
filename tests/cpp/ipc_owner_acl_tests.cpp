/*
Copyright (C) 2026 CantorAI Inc. and The XLang Foundation
Licensed under the Apache License, Version 2.0
*/
#define NOMINMAX
#include "ipc/server_owner_acl_win32.h"
#include <iostream>
#include <string>

int main() {
  using xlang3::ipc::ServerOwnerAcl;
  ServerOwnerAcl policy(true);
  if (!policy.ready()) return 1;
  const auto name = L"Local\\XLang3.Owner.Test." + std::to_wstring(GetCurrentProcessId());
  const auto mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, policy.get(), PAGE_READWRITE,
                                          0, 4096, name.c_str());
  const auto mutex = CreateMutexW(policy.get(), FALSE, nullptr);
  const auto event = CreateEventW(policy.get(), FALSE, FALSE, nullptr);
  const auto client = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
  const bool ok = policy.accepts(mapping) && policy.accepts(mutex) && policy.accepts(event) && client;
  for (HANDLE handle : {client, mapping, mutex, event}) if (handle) CloseHandle(handle);
  if (!ok) return 2;

  // An unrelated descriptor must never count as the protected owner ACL.
  ACL empty{};
  SECURITY_DESCRIPTOR sd{};
  if (!InitializeAcl(&empty, sizeof(empty), ACL_REVISION) ||
      !InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) ||
      !SetSecurityDescriptorDacl(&sd, TRUE, &empty, FALSE)) return 3;
  SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), &sd, FALSE};
  HANDLE other = CreateEventW(&attributes, FALSE, FALSE, nullptr);
  if (!other) return 4;
  const bool rejected = !policy.accepts(other);
  CloseHandle(other);
  if (!rejected) return 5;
  std::cout << "Windows IPC owner ACL checks passed\n";
  return 0;
}
