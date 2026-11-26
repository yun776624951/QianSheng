/* A decoy "winmm.dll" placed next to test_dll_search_order.exe. It exports nothing useful: if the
   loader ever picked it instead of System32\winmm.dll, the test program could not even start. */
__declspec(dllexport) int qs_decoy_winmm_marker(void) { return 42; }
