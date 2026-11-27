#pragma once

#include <memory>
#include <string>

// Research-only, serial calls on the driver's main thread. No SQLite row ID crosses this ABI.
extern "C" {
__declspec(dllexport) int __cdecl p37_open(const wchar_t* work);
__declspec(dllexport) int __cdecl p37_sample(int arm, int op, const wchar_t* sql,
    const wchar_t* oracle_sql, const wchar_t* word, const wchar_t* required_slots,
    int ordinal, double* read_ms, double* present_ms, long long* units);
__declspec(dllexport) void __cdecl p37_close();
__declspec(dllexport) int __cdecl p37_selftest();
// P38 opens all five fixed session files; release with p37_close().
__declspec(dllexport) int __cdecl p38_open(const wchar_t* work);
// I=0, C=1, M=2, Z=3, C geometric=4. Ordinals match P37. units = raw UTF-16 bytes.
// metrics[0..5]: total ms, SQLite fetch/materialization ms, output allocation/copy ms,
// codec ms, residual ms (including finish), output string capacity increases.
// With profile=0 only total is populated; validation is outside both timing modes.
__declspec(dllexport) int __cdecl p38_body(int arm, int ordinal, int profile, double* metrics, long long* units);
__declspec(dllexport) int __cdecl p38_selftest();
__declspec(dllexport) int __cdecl p39_query(int arm, int op, const wchar_t* sql,
    const wchar_t* oracle, const wchar_t* word, const wchar_t* slots, double* ms, long long* units);
// P40 opens A/I/C/Z/S/E (no M), closed by p37_close. Both APIs use I=0,Z=1,S=2,E=3.
// Query-only P41 arm 4 uses the same S file with the fixed native ASCII literal predicate.
// Body ordinals, timing modes, six metrics and returned units are identical to P38.
__declspec(dllexport) int __cdecl p40_open(const wchar_t* work);
__declspec(dllexport) int __cdecl p40_body(int arm, int ordinal, int profile, double* metrics, long long* units);
__declspec(dllexport) int __cdecl p40_query(int arm, int op, const wchar_t* sql,
    const wchar_t* oracle, const wchar_t* word, const wchar_t* slots, double* ms, long long* units);
}

// Defined by the UI delegate in the same DLL. Negative/nonfinite denotes failure.
double p37_present(std::shared_ptr<const std::wstring> body);
