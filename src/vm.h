// Axiom — maszyna rejestrowa dla prostych funkcji (vm.cpp). Funkcje, których kod nie używa konstrukcji wymagających
// zasięgów w pamięci (domknięcia, try, with, match...), są przy pierwszym wywołaniu tłumaczone na instrukcje
// działające na rejestrach. Pozostałe wykonuje interpreter drzewa; wynik programu jest taki sam.
#pragma once
#include "fast.h"

namespace ax {

struct VmCode;
extern bool g_vmEnabled;         // AXIOM_VM=0 wyłącza (porównywanie z interpreterem drzewa)

// Kod funkcji gotowy do wywołania z tymi argumentami (metoda: argv[0] to this) albo nullptr = interpreter drzewa.
// Wywołujący sprawdza wcześniej plainFunction(f) i liczbę argumentów.
VmCode* vmReadySlow(Interp& I, FunctionObj* f, const Value* argv);
AX_INLINE VmCode* vmReady(Interp& I, FunctionObj* f, const Value* argv) {
    return f->decl->vmState == 2 ? nullptr : vmReadySlow(I, f, argv);
}
// Przejmuje wartości z argv. Błąd: Value::err() i wyjątek w Interp::pending (albo AxThrow, jak finishSimpleE).
Value vmCall(Interp& I, FunctionObj* f, VmCode* c, Value* argv);

} // namespace ax
