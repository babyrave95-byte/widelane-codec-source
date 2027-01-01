#pragma once
// Loggen: en textfil för varje gång programmet körs, så att det går att se efteråt vad som gick fel.
// Samma filer (crash_log.h, crash_log.cpp och tests/crash_log_test.cpp) i widelane-codec och wl-cue. Ändra i båda.
// Ingenting skickas någonstans. Skriv aldrig lösenord i den.
//
//   2027-01-01 21.45.12.txt           avslutad som den ska (eller den som körs nu)
//   2027-01-01 21.45.12 crashed.txt   kraschade, tvingades avslutas eller förlorade strömmen
//   2027-01-01 21.45.12 crashed.dmp   (Windows) eller .ips (Mac): för en felsökare
//
// Mac: ~/Library/Logs/Widelane/<program>, Windows: %LOCALAPPDATA%\Widelane\Logs\<program>. WL_LOG_DIR väljer en annan plats, för prov.
// Det som skrivs till std::cerr hamnar i loggen som varning, och std::clog som vanlig rad.
#include <string>

namespace crashlog {

// Anropas först i main. Tittar också om förra gången slutade illa.
void start(const char* program, const char* version);
// Sist i main. Utan den räknas körningen som en krasch.
void stop();

void info(const std::string& text);
void warn(const std::string& text);
// Skriver bara när texten är en annan än förra gången för samma sak.
void state(const char* what, const std::string& text);

// Varje varv i huvudslingan. Står den still i fem sekunder skrivs det i loggen.
void alive();

// Vad som hände förra gången, tomt om allt gick bra. Töms av dismiss().
const std::string& last_time();
void dismiss();
// Öppnar mappen med loggen markerad: den från kraschen om last_time() har något, annars den som skrivs nu.
void show();

}
