/*
 * main.cpp - Versione C++ del display MQTT per Raspberry Pi
 *
 * Replica le funzionalità dello script main.py:
 * - Lettura config.json (compatibile con la versione Python)
 * - Client MQTT (Paho)
 * - Rendering su framebuffer (SDL2) a 16-bit
 *
 * 🛠️ INSTALLAZIONE DIPENDENZE (Esegui su Raspberry Pi):
 * sudo apt update && sudo apt install build-essential libsdl2-dev libsdl2-ttf-dev \
 *      libpaho-mqtt-dev nlohmann-json3-dev fonts-dejavu-core libsmbclient-dev mpv
 *
 * 🔨 COMPILAZIONE:
 * g++ -std=c++17 main.cpp -o main -lSDL2 -lSDL2_ttf -lpaho-mqtt3c
 *
 * 🚀 ESECUZIONE:
 * sudo ./main
 */

#include <iostream>
#include <fstream>
#include <string>
#include <thread>
#include <mutex>
#include <chrono>
#include <cstring>
#include <csignal>
#include <cerrno> // For errno and strerror
#include <ctime>
#include <algorithm>
#include <filesystem>
#include <random>
#include <sys/stat.h> // Per mkfifo
#include <vector>
#include <cstdlib>
#include <sys/ioctl.h>
#include <linux/kd.h>
#include <fcntl.h>
#include <unistd.h>
#include <linux/fb.h> // Necessario per FBIOBLANK
#include <ifaddrs.h>
#include <arpa/inet.h>

// Librerie esterne
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <MQTTClient.h>
#include <nlohmann/json.hpp>

using json = nlohmann::json;
using namespace std;
namespace fs = std::filesystem;

// --- Stati Applicazione ---
enum AppState { STATE_MQTT, STATE_MUSIC_LIST, STATE_PLAYER, STATE_BLUETOOTH };
AppState current_state = STATE_MQTT;

// --- Variabili Globali ---
const string CONFIG_FILE = "config.json";
string mqtt_message = "In attesa di dati...";
mutex msg_mutex; // Per proteggere l'accesso a mqtt_message tra thread
bool running = true;
vector<pair<string, string>> bluetooth_devices;
bool bluetooth_scanning = false;
mutex bt_mutex;
uint32_t player_start_time = 0;
const string MPV_IPC_PIPE = "/tmp/mpv_socket"; // Percorso della named pipe per IPC
bool bt_connected = false;
string bt_connected_name = "";
mutex bt_status_mutex;
string bt_connected_mac_address = ""; // Nuovo: per memorizzare il MAC del dispositivo BT connesso
vector<string> music_folders;
vector<string> playlist;
int scroll_offset = 0;
string current_song_title = "";
string samba_error_message;
bool samba_error_active = false;

// --- Funzioni di Disegno Icone ---
void draw_icon_home(SDL_Surface* s, int x, int y, uint32_t color) {
    // Base della casa
    SDL_Rect base = {x + 10, y + 20, 30, 20}; SDL_FillRect(s, &base, color);
    // Tetto (disegnato a strati per semplicità)
    for(int i=0; i<15; i++) {
        SDL_Rect layer = {x + 25 - i, y + 5 + i, i * 2, 1};
        SDL_FillRect(s, &layer, color);
    }
    // Porta
    SDL_Rect door = {x + 20, y + 30, 10, 10}; SDL_FillRect(s, &door, SDL_MapRGB(s->format, 0, 0, 0));
}

void draw_icon_bluetooth(SDL_Surface* s, int x, int y, uint32_t color) {
    // Simbolo stilizzato Bluetooth
    SDL_Rect line = {x + 24, y + 10, 2, 30}; SDL_FillRect(s, &line, color);
    for(int i=0; i<10; i++) {
        SDL_Rect d1 = {x + 24 + i, y + 10 + i, 2, 1}; SDL_FillRect(s, &d1, color);
        SDL_Rect d2 = {x + 24 + i, y + 30 - i, 2, 1}; SDL_FillRect(s, &d2, color);
        SDL_Rect d3 = {x + 24 + i, y + 20 + i, 2, 1}; SDL_FillRect(s, &d3, color);
        SDL_Rect d4 = {x + 24 + i, y + 40 - i, 2, 1}; SDL_FillRect(s, &d4, color);
    }
}

// Funzione per recuperare i metadati (Titolo/Artista) da MPV via IPC
void update_mpv_metadata() {
    static uint32_t last_check = 0;
    if (SDL_GetTicks() - last_check < 2000) return; // Aggiorna ogni 2 secondi
    last_check = SDL_GetTicks();

    // Controllo esistenza socket per evitare chiamate a vuoto
    if (access(MPV_IPC_PIPE.c_str(), F_OK) != 0) return;

    // Interroga mpv per la proprietà media-title (titolo brano)
    // Usiamo una timeout con socat per evitare che il thread si blocchi se mpv non risponde
    string cmd = "echo '{\"command\": [\"get_property\", \"media-title\"]}' | socat -t 1 - UNIX-CONNECT:" + MPV_IPC_PIPE + " 2>/dev/null";
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return;

    char buffer[512];
    string result = "";
    if (fgets(buffer, sizeof(buffer), pipe)) result = buffer;
    pclose(pipe);

    try {
        if (result.empty()) return;
        auto j = json::parse(result);
        if (j.contains("data") && j["data"].is_string() && j["data"].get<string>() != "") {
            current_song_title = j["data"].get<string>();
        } else {
            // Fallback: se il titolo nei tag è vuoto, prova a prendere il nome del file fisico
            string cmd_file = "echo '{\"command\": [\"get_property\", \"filename\"]}' | socat - UNIX-CONNECT:" + MPV_IPC_PIPE + " 2>/dev/null";
            FILE* pipe_f = popen(cmd_file.c_str(), "r");
            if (pipe_f) {
                char buffer_f[512];
                if (fgets(buffer_f, sizeof(buffer_f), pipe_f)) {
                    auto j_f = json::parse(buffer_f);
                    if (j_f.contains("data")) current_song_title = j_f["data"].get<string>();
                }
                pclose(pipe_f);
            }
        }
    } catch (...) { /* Errore nel parsing o MPV non ancora pronto */ }
}

void draw_icon_player(SDL_Surface* s, int type, int x, int y, uint32_t color) {
    if (type == 0) { // Play/Pause (Combinato)
        SDL_Rect bar1 = {x + 15, y + 15, 7, 20}; SDL_FillRect(s, &bar1, color);
        SDL_Rect bar2 = {x + 28, y + 15, 7, 20}; SDL_FillRect(s, &bar2, color);
    } else if (type == 1) { // Next
        for(int i=0; i<15; i++) {
            SDL_Rect l = {x + 15 + i, y + 15 + i/2, 1, 20 - i}; SDL_FillRect(s, &l, color);
            SDL_Rect l2 = {x + 25 + i, y + 15 + i/2, 1, 20 - i}; SDL_FillRect(s, &l2, color);
        }
    } else if (type == -1) { // Prev
        for(int i=0; i<15; i++) {
            SDL_Rect l = {x + 35 - i, y + 15 + i/2, 1, 20 - i}; SDL_FillRect(s, &l, color);
            SDL_Rect l2 = {x + 25 - i, y + 15 + i/2, 1, 20 - i}; SDL_FillRect(s, &l2, color);
        }
    } else if (type == 2) { // Plus
        SDL_Rect h = {x + 15, y + 23, 20, 4}; SDL_FillRect(s, &h, color);
        SDL_Rect v = {x + 23, y + 15, 4, 20}; SDL_FillRect(s, &v, color);
    } else if (type == -2) { // Minus
        SDL_Rect h = {x + 15, y + 23, 20, 4}; SDL_FillRect(s, &h, color);
    }
    else if (type == 3) { // Output icon (speaker with arrows)
        // Speaker body
        SDL_Rect speaker_body = {x + 15, y + 15, 15, 20}; SDL_FillRect(s, &speaker_body, color);
        // Speaker cone/head
        SDL_Rect speaker_head = {x + 30, y + 20, 5, 10}; SDL_FillRect(s, &speaker_head, color);
        // Arrows for output
        SDL_Rect arrow1_h = {x + 38, y + 18, 8, 2}; SDL_FillRect(s, &arrow1_h, color);
        SDL_Rect arrow1_v1 = {x + 44, y + 16, 2, 2}; SDL_FillRect(s, &arrow1_v1, color);
        SDL_Rect arrow1_v2 = {x + 44, y + 20, 2, 2}; SDL_FillRect(s, &arrow1_v2, color);
        SDL_Rect arrow2_h = {x + 38, y + 30, 8, 2}; SDL_FillRect(s, &arrow2_h, color);
        SDL_Rect arrow2_v1 = {x + 38, y + 28, 2, 2}; SDL_FillRect(s, &arrow2_v1, color);
        SDL_Rect arrow2_v2 = {x + 38, y + 32, 2, 2}; SDL_FillRect(s, &arrow2_v2, color);
    }
}

// Scansione ricorsiva locale per trovare file musicali
void scan_music_recursive(const string& base_path) {
    try {
        for (const auto& entry : fs::recursive_directory_iterator(base_path)) {
            if (entry.is_regular_file()) {
                string ext = entry.path().extension().string();
                transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
                
                if (ext == ".mp3" || ext == ".wav" || ext == ".flac" || ext == ".m4a") {
                    playlist.push_back(entry.path().string());
                }
            }
        }
    } catch (const fs::filesystem_error& e) {
        cerr << "Errore scansione: " << e.what() << endl;
    }
}

// Scansione dispositivi Bluetooth
void scan_bluetooth() {
    {
        lock_guard<mutex> lock(bt_mutex);
        bluetooth_scanning = true;
        bluetooth_devices.clear();
    }
    
    // Tenta di sbloccare e accendere il controller
    system("sudo rfkill unblock bluetooth");
    system("bluetoothctl agent on > /dev/null 2>&1");
    system("bluetoothctl power on > /dev/null 2>&1");
    
    // Avvia una scansione (10 secondi) per dare tempo alla risoluzione dei nomi (SDP)
    system("timeout 10s bluetoothctl scan on > /dev/null 2>&1");
    
    // Nota: bluetoothctl devices mostra solo dispositivi già accoppiati o visti.
    // Per nuovi dispositivi servirebbe un comando "scan on" in background.
    FILE* pipe = popen("bluetoothctl devices", "r");
    if (!pipe) return;
    char buffer[256];
    while (fgets(buffer, sizeof(buffer), pipe)) {
        string line = buffer;
        // Rimuove spazi bianchi all'inizio e alla fine
        line.erase(0, line.find_first_not_of(" \t\r\n"));
        line.erase(line.find_last_not_of(" \t\r\n") + 1);
        if (line.empty()) continue;

        // Formato standard bluetoothctl: "Device AA:BB:CC:DD:EE:FF Nome"
        if (line.find("Device ") != 0 || line.length() < 24) continue;

        string mac = line.substr(7, 17);
        string name = (line.length() > 25) ? line.substr(25) : mac;

        // Rimuove eventuali spazi extra all'inizio del nome
        name.erase(0, name.find_first_not_of(" "));
        
        // Pulizia nome
        name.erase(name.find_last_not_of(" \n\r\t") + 1);
        if (!name.empty() && !mac.empty()) {
            lock_guard<mutex> lock(bt_mutex);
            bluetooth_devices.push_back({name, mac});
        }
    }
    pclose(pipe);

    lock_guard<mutex> lock(bt_mutex);
    bluetooth_scanning = false;
}

// Funzione per connettere un dispositivo specifico
void connect_bluetooth_device(string mac) {
    if (mac.empty()) return;
    system("sudo rfkill unblock bluetooth");
    system("bluetoothctl agent on > /dev/null 2>&1");
    system("bluetoothctl power on > /dev/null 2>&1");
    // Il trust è fondamentale per permettere le riconnessioni automatiche
    system(("bluetoothctl trust " + mac + " > /dev/null 2>&1").c_str());
    // Un piccolo ritardo aiuta il controller ad essere pronto prima del comando connect
    system(("sleep 2 && bluetoothctl connect " + mac + " > /dev/null 2>&1 &").c_str());
}

// Funzione per monitorare lo stato della connessione Bluetooth in background
void check_bluetooth_status_loop() {
    while (running) {
        FILE* pipe = popen("bluetoothctl info", "r");
        bool connected = false;
        string name = "";
        string mac_addr = "";
        if (pipe) {
            char buffer[256];
            while (fgets(buffer, sizeof(buffer), pipe)) {
                string line = buffer;
                if (line.find("Connected: yes") != string::npos) {
                    connected = true;
                }
                if (line.find("Name:") != string::npos) {
                    name = line.substr(line.find("Name:") + 6);
                    name.erase(0, name.find_first_not_of(" \t"));
                    name.erase(name.find_last_not_of(" \n\r\t") + 1);
                }
                // Estrai l'indirizzo MAC dalla riga "Device XX:XX:XX:XX:XX:XX" se presente
                if (line.find("Device ") != string::npos && line.length() >= 24 && line.substr(7, 2) != " ") {
                    mac_addr = line.substr(7, 17);
                }
            }
            pclose(pipe);
        }
        {
            lock_guard<mutex> lock(bt_status_mutex);
            bt_connected = connected;
            bt_connected_name = connected ? name : "";
            bt_connected_mac_address = connected ? mac_addr : ""; // Memorizza il MAC se connesso
        }
        this_thread::sleep_for(chrono::seconds(5));
    }
}

// Funzione per ottenere la percentuale del volume attuale
int get_current_volume_percentage(bool is_bluetooth) {
    string command_output;
    string mixer_controls[] = {"Master", "PCM", "Headphone", "A2DP"}; // Ordine di preferenza

    for (const string& control : mixer_controls) {
        string cmd;
        if (is_bluetooth) {
            // Eseguiamo amixer come utente igino per accedere al mixer software di PipeWire/Pulse
            cmd = "sudo -u igino XDG_RUNTIME_DIR=/run/user/1000 amixer sget 'Master' 2>/dev/null || sudo -u igino XDG_RUNTIME_DIR=/run/user/1000 amixer sget 'PCM' 2>/dev/null";
        } else {
            cmd = "amixer sget '" + control + "' 2>&1";
        }
        
        FILE* pipe = popen(cmd.c_str(), "r");
        if (!pipe) continue;

        char buffer[256];
        while (fgets(buffer, sizeof(buffer), pipe) != NULL) {
            command_output += buffer;
        }
        pclose(pipe);

        // Cerca "Playback volume: XX%" o "[XX%]"
        size_t pos = command_output.find("Playback volume:");
        if (pos != string::npos) {
            pos = command_output.find("%", pos);
            if (pos != string::npos) {
                size_t start = command_output.rfind(" ", pos);
                if (start != string::npos) {
                    string vol_str = command_output.substr(start + 1, pos - start - 1);
                    try { return stoi(vol_str); } catch (...) { /* Fall through to next control */ }
                }
            }
        }
        pos = command_output.find("[");
        while (pos != string::npos) {
            size_t end_bracket = command_output.find("%]", pos);
            if (end_bracket != string::npos) {
                size_t start_percent = pos + 1;
                string vol_str = command_output.substr(start_percent, end_bracket - start_percent);
                try { return stoi(vol_str); } catch (...) { /* Continue searching */ }
            }
            pos = command_output.find("[", pos + 1);
        }
        if (is_bluetooth) break; // In BT usiamo solo A2DP, se fallisce usciamo
    }
    return -1; // Indica fallimento
}

// Regola il volume di sistema (ALSA per Jack o BlueALSA per Bluetooth)
void change_system_volume(int delta, bool is_bluetooth) {
    string sign = (delta > 0) ? "+" : "-";
    string cmd;
    if (is_bluetooth) 
        // Eseguiamo come utente per sincronizzare correttamente il volume Bluetooth
        cmd = "sudo -u igino XDG_RUNTIME_DIR=/run/user/1000 amixer sset 'Master' " + to_string(abs(delta)) + "%" + sign + " > /dev/null 2>&1 &";
   else 
        cmd = "amixer sset 'Master' " + to_string(abs(delta)) + "%" + sign + " > /dev/null 2>&1 &";
    system(cmd.c_str());
}

// --- Funzione per ottenere l'IP locale ---
string get_ip_address() {
    struct ifaddrs *ifAddrStruct = NULL;
    struct ifaddrs *ifa = NULL;
    void *tmpAddrPtr = NULL;
    string ip = "No IP";

    if (getifaddrs(&ifAddrStruct) == -1) return ip;

    for (ifa = ifAddrStruct; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr) continue;
        if (ifa->ifa_addr->sa_family == AF_INET) { // IPv4
            tmpAddrPtr = &((struct sockaddr_in *)ifa->ifa_addr)->sin_addr;
            char addressBuffer[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, tmpAddrPtr, addressBuffer, INET_ADDRSTRLEN);
            if (string(ifa->ifa_name) != "lo") {
                ip = addressBuffer;
            }
        }
    }
    if (ifAddrStruct) freeifaddrs(ifAddrStruct);
    return ip;
}

// --- Gestione Segnali (CTRL+C) ---
void signal_handler(int) {
    cout << "\nInterruzione manuale (CTRL+C)" << endl;
    running = false;
}

// --- Callback MQTT ---
int msgarrvd(void *, char *topicName, int, MQTTClient_message *message) {
    lock_guard<mutex> lock(msg_mutex);
    if (message->payloadlen > 0) {
        mqtt_message = string((char*)message->payload, message->payloadlen);
    } else {
        mqtt_message = "";
    }
    MQTTClient_freeMessage(&message);
    MQTTClient_free(topicName);
    return 1;
}

void connlost(void *, char *cause) {
    lock_guard<mutex> lock(msg_mutex);
    mqtt_message = "Conn Lost";
    cout << "Connessione MQTT persa. Causa: " << (cause ? cause : "Sconosciuta") << endl;
}

int main() {
    // Registra gestore per CTRL+C
    signal(SIGINT, signal_handler);

    // --- 1. Configurazione ---
    json config;
    ifstream f(CONFIG_FILE);
    if (!f.good()) {
        cout << "\n--- Configurazione MQTT Primo Avvio (C++) ---" << endl;
        string server, user, pw, topic;
        
        cout << "Server MQTT (IP): "; cin >> server;
        
        cout << "User (invio per nessuno): "; 
        cin.ignore(); getline(cin, user); 
        
        cout << "Password (invio per nessuno): "; 
        getline(cin, pw);
        
        cout << "Topic da visualizzare: "; 
        getline(cin, topic);
        
        config = {
            {"server", server},
            {"user", user},
            {"password", pw},
            {"topic", topic}
        };
        
        ofstream o(CONFIG_FILE);
        o << config.dump(4) << endl;
        cout << "Configurazione salvata in " << CONFIG_FILE << ".\n" << endl;
    } else {
        f >> config;
    }

    // Avvia il thread di monitoraggio Bluetooth
    thread(check_bluetooth_status_loop).detach();

    // --- Auto-connessione Bluetooth all'avvio ---
    if (config.contains("last_bt_mac") && !config["last_bt_mac"].get<string>().empty()) {
        string last_mac = config["last_bt_mac"].get<string>();
        cout << "Tentativo di connessione automatica a: " << last_mac << " tra 5 secondi..." << endl;
        thread([last_mac]() {
            sleep(5); // Attende che i servizi di sistema (bluez) siano pronti all'avvio
            connect_bluetooth_device(last_mac);
        }).detach();
    }

    // --- 2. Setup MQTT ---
    MQTTClient client;
    MQTTClient_create(&client, config["server"].get<string>().c_str(), "RPi_Display_CPP", MQTTCLIENT_PERSISTENCE_NONE, NULL);
    
    MQTTClient_connectOptions conn_opts = MQTTClient_connectOptions_initializer;
    conn_opts.keepAliveInterval = 20;
    conn_opts.cleansession = 1;
    
    string user = config["user"];
    string pw = config["password"];
    if (!user.empty()) {
        conn_opts.username = user.c_str();
        conn_opts.password = pw.c_str();
    }

    MQTTClient_setCallbacks(client, NULL, connlost, msgarrvd, NULL);

    if (MQTTClient_connect(client, &conn_opts) != MQTTCLIENT_SUCCESS) {
        cerr << "Errore: Impossibile connettersi al broker MQTT." << endl;
        mqtt_message = "Err MQTT";
    } else {
        cout << "Connesso a MQTT. Sottoscrizione a: " << config["topic"] << endl;
        MQTTClient_subscribe(client, config["topic"].get<string>().c_str(), 0);
    }

    // --- 3. Setup Grafica e Framebuffer ---
    // Configurazione Hint per Input su Driver Dummy
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "1"); // Tratta il touch come mouse
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "1"); // Viceversa
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1"); // Evita conflitti con i segnali di sistema
    
    // Stampa i driver video disponibili per debug
    cout << "Driver SDL disponibili: ";
    for (int i = 0; i < SDL_GetNumVideoDrivers(); ++i) {
        cout << SDL_GetVideoDriver(i) << " ";
    }
    cout << endl;

    // Tentativo 1: KMSDRM (Standard per Raspberry Pi recenti con driver VC4)
    setenv("SDL_VIDEODRIVER", "kmsdrm", 1);
    
    if (SDL_Init(SDL_INIT_EVERYTHING) < 0) {
        cout << "Driver kmsdrm fallito (" << SDL_GetError() << "). Tentativo 2: evdev..." << endl;
        
        // Tentativo 2: evdev (Visto che è presente nella tua lista driver!)
        // Questo driver è specifico per gestire input senza output video grafico su embedded
        setenv("SDL_VIDEODRIVER", "evdev", 1);
        
        if (SDL_Init(SDL_INIT_EVERYTHING) < 0) {
            cout << "Driver evdev fallito (" << SDL_GetError() << "). Tentativo 3: fbcon..." << endl;
            
            // Tentativo 3: fbcon
            setenv("SDL_VIDEODRIVER", "fbcon", 1);
            setenv("SDL_FBDEV", "/dev/fb0", 1);

            if (SDL_Init(SDL_INIT_EVERYTHING) < 0) {
                cout << "Driver fbcon fallito (" << SDL_GetError() << "). Tentativo 4: dummy..." << endl;

                // Tentativo 4: dummy (Fallback assoluto)
                setenv("SDL_VIDEODRIVER", "dummy", 1);
                if (SDL_Init(SDL_INIT_EVERYTHING) < 0) {
                    cerr << "Errore critico SDL: " << SDL_GetError() << endl;
                    return 1;
                }
            }
        }
    }
    
    cout << "Video Driver in uso: " << SDL_GetCurrentVideoDriver() << endl;

    if (TTF_Init() == -1) {
        cerr << "TTF Init Error: " << TTF_GetError() << endl;
        return 1;
    }

    // --- FIX INPUT: Creazione Finestra Fittizia ---
    // Anche se usiamo il driver "dummy", SDL richiede una finestra logica per
    // agganciare il focus della tastiera e del mouse/touch.
    SDL_Window *window = SDL_CreateWindow("MQTT Touch Receiver", 0, 0, 480, 320, SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN);
    
    // Forza la cattura dell'input sulla finestra
    if (window) {
        SDL_SetWindowGrab(window, SDL_TRUE);
        SDL_RaiseWindow(window); // Tenta di portare la finestra in primo piano (focus)
    }

    // Debug: Verifica se SDL vede il touch
    int num_touch = SDL_GetNumTouchDevices();
    cout << "Info: Dispositivi Touch rilevati da SDL: " << num_touch << endl;
    for(int i=0; i<num_touch; i++) {
        cout << "  - Touch Device ID: " << SDL_GetTouchDevice(i) << endl;
    }

    // Creiamo una surface a 16-bit (RGB565) esplicita
    SDL_Surface *screen = SDL_CreateRGBSurfaceWithFormat(0, 480, 320, 16, SDL_PIXELFORMAT_RGB565);
    if (!screen) {
        cerr << "Errore creazione surface: " << SDL_GetError() << endl;
        return 1;
    }

    // Apertura diretta del device framebuffer
    const char* fb_device = "/dev/fb1";
    int fb_fd = open(fb_device, O_RDWR); // Usiamo open per un file descriptor non bufferizzato
    if (fb_fd == -1) {
        cerr << "Attenzione: " << fb_device << " non trovato. Provo /dev/fb0..." << endl;
        fb_device = "/dev/fb0";
        fb_fd = open(fb_device, O_RDWR);
        if (fb_fd == -1) {
            cerr << "Errore critico: Impossibile aprire device framebuffer." << endl;
            return 1;
        }
    }

    // Forza lo schermo a rimanere acceso (disabilita blanking hardware)
    ioctl(fb_fd, FBIOBLANK, FB_BLANK_UNBLANK);

    // --- FIX SFARFALLIO: Disabilita Console Testuale ---
    // Silenziamo i log del kernel (evita che appaiano scritte bianche improvvise)
    system("sudo dmesg -n 1");
    
    // Aggressivo: nasconde cursore e imposta testo nero su sfondo nero per tty1
    system("setterm -cursor off -foreground black -background black -clear all > /dev/tty1");

    int tty_fd = open("/dev/tty1", O_RDWR);
    if (tty_fd != -1) {
        // Sequenza: Pulisce, Home, Nasconde Cursore, Colore Nero/Nero (\033[30;40m)
        const char* init_seq = "\033[2J\033[H\033[?25l\033[30;40m";
        write(tty_fd, init_seq, strlen(init_seq));

        // Forza la modalità grafica per fermare il rendering del cursore/testo del kernel
        ioctl(tty_fd, KDSETMODE, KD_GRAPHICS);
    }
    // --------------------------------------------------

    // Caricamento Font (cerca percorsi standard RPi)
    TTF_Font *font_large = TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 175);
    TTF_Font *font_small = TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 30);
    TTF_Font *font_tiny = TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 18);
    
    if (!font_large || !font_small || !font_tiny) {
        cerr << "Warning: Font DejaVuSans non trovato. Il testo potrebbe non apparire." << endl;
        cerr << "Installa con: sudo apt install fonts-dejavu-core" << endl;
    }

    SDL_Color white = {255, 255, 255, 255};
    SDL_Color black = {0, 0, 0, 255};
    SDL_Color red = {255, 0, 0, 255};

    int touch_x = -1, touch_y = -1;
    string current_ip = get_ip_address();
    bool inverted_colors = false;
    bool screensaver_active = false;
    auto last_interaction = chrono::steady_clock::now();
    json config_data = config; // Copia locale per accesso rapido

    // --- 4. Ciclo Principale ---
    while (running) {
        // Gestione Eventi (Touchscreen/Mouse)
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            // Aggiorna il timestamp dell'ultima interazione per ogni evento di input
            if (event.type == SDL_FINGERDOWN || event.type == SDL_FINGERMOTION || 
                event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEMOTION ||
                event.type == SDL_KEYDOWN) {
                if (screensaver_active) {
                    screensaver_active = false;
                    last_interaction = chrono::steady_clock::now();
                    continue; // Consuma l'evento per "svegliare" lo schermo senza premere tasti
                } else if (samba_error_active) { // Dismiss Samba error on any interaction
                    samba_error_active = false;
                    continue;
                }
                last_interaction = chrono::steady_clock::now();
            }

            // --- DEBUG INPUT: Decommenta per vedere i codici evento ---
            cout << "Evento ricevuto: " << event.type << endl; 

            if (event.type == SDL_QUIT) {
                running = false;
            } else if (event.type == SDL_KEYDOWN) {
                cout << "Tasto premuto: " << event.key.keysym.sym << endl; // Debug tastiera
                if (event.key.keysym.sym == SDLK_MINUS || event.key.keysym.sym == SDLK_KP_MINUS) {
                    running = false;
                }
            } else if (event.type == SDL_MOUSEBUTTONDOWN) {
                // Ignoriamo i click del mouse 'grezzi' per il disegno perché spesso
                // hanno coordinate fuori scala (es. 0-4096) con il driver evdev.
                // Ci affidiamo a SDL_FINGER* qui sotto.
                cout << "Mouse Raw: " << event.button.x << ", " << event.button.y << endl;
            } else if (event.type == SDL_FINGERDOWN || event.type == SDL_FINGERMOTION) {
                float x = event.tfinger.x;
                float y = event.tfinger.y;
                float dx = event.tfinger.dx;
                float dy = event.tfinger.dy;

                // --- CALIBRAZIONE TOUCH ---
                // Se il tocco non corrisponde al dito, modifica queste flag:
                bool swap_xy = true;  // Metti 'true' se muovendo X si muove Y (assi scambiati)
                bool invert_x = false; // Metti 'true' se il tocco va al contrario in orizzontale
                bool invert_y = true; // Metti 'true' se il tocco va al contrario in verticale

                if (swap_xy) { std::swap(x, y); std::swap(dx, dy); }
                if (invert_x) x = 1.0f - x;
                if (invert_y) { y = 1.0f - y; dy = -dy; }

                // Conversione da 0.0-1.0 a Pixel reali (480x320)
                touch_x = (int)(x * 480);
                touch_y = (int)(y * 320);

                // Verifica click sui pulsanti della barra superiore (Y < 50)
                if (event.type == SDL_FINGERDOWN && touch_y < 50) {
                    if (touch_x > 10 && touch_x < 60) {
                        current_state = STATE_MQTT; // H: Home
                    } else if (touch_x > 70 && touch_x < 120) {
                        // Pulsante Bluetooth
                        current_state = STATE_BLUETOOTH;
                        scroll_offset = 0;
                        if (!bluetooth_scanning) {
                            thread(scan_bluetooth).detach();
                        }
                    } else if (touch_x > 430) { 
                        running = false; // X: Esci
                    } else if (touch_x > 370 && touch_x < 420) {
                        system("sudo reboot"); // R: Riavvia
                    } else if (touch_x > 310 && touch_x < 360) {
                        // C: Invia "ciao"
                        MQTTClient_message pubmsg = MQTTClient_message_initializer;
                        string msg_str = "ciao";
                        pubmsg.payload = (void*)msg_str.c_str();
                        pubmsg.payloadlen = msg_str.length();
                        pubmsg.qos = 0;
                        pubmsg.retained = 0;
                        MQTTClient_publishMessage(client, config["topic"].get<string>().c_str(), &pubmsg, NULL);
                    } else if (touch_x > 250 && touch_x < 300) {
                        // K: Calibrazione - Specifichiamo il framebuffer corretto
                        cout << "[DEBUG] Avvio ts_calibrate su " << fb_device << "..." << endl;
                        // Spostiamo sudo all'inizio per assicurarci che le variabili d'ambiente passino correttamente
                        std::string cmd = "sudo TSLIB_FBDEVICE=" + std::string(fb_device) + " TSLIB_TSDEVICE=/dev/input/event0 ts_calibrate";
                        int result = system(cmd.c_str());
                        if (result != 0) cerr << "[ERRORE] ts_calibrate non riuscito. Assicurati che libts-bin sia installato." << endl;
                        cout << "[DEBUG] Calibrazione terminata con codice: " << result << endl;
                    } else if (touch_x > 190 && touch_x < 240) {
                        current_state = STATE_MQTT; 
                        inverted_colors = !inverted_colors; // Inverti colori
                    } else if (touch_x > 130 && touch_x < 180) {
                        // Pulsante Musica (Viola)
                        if (!config_data.contains("music_path")) {
                            // Visualizziamo un messaggio temporaneo sullo schermo SPI
                            SDL_FillRect(screen, NULL, SDL_MapRGB(screen->format, 0, 0, 0));
                            SDL_Surface* txt_warn = TTF_RenderUTF8_Blended(font_small, "CONTROLLA TERMINALE!", red);
                            if (txt_warn) {
                                SDL_Rect r_w = { (480 - txt_warn->w)/2, (320 - txt_warn->h)/2, 0, 0 };
                                SDL_BlitSurface(txt_warn, NULL, screen, &r_w);
                                SDL_FreeSurface(txt_warn);
                            }
                            lseek(fb_fd, 0, SEEK_SET);
                            write(fb_fd, screen->pixels, screen->w * screen->h * 2);

                            cout << "\n--- CONFIGURAZIONE PERCORSO MUSICA ---" << endl;
                            string path;
                            cout << "> Inserisci il percorso locale della cartella montata (es. /home/igino/musica/): "; 
                            cin >> path;
                            
                            config_data["music_path"] = path;
                            config = config_data; // Aggiorna la variabile globale
                            ofstream o(CONFIG_FILE); o << config_data.dump(4) << endl;
                        }
                        
                        // Carica Elenco Cartelle
                        music_folders.clear();
                        try {
                            fs::path p(config_data["music_path"].get<string>());
                            if (fs::exists(p) && fs::is_directory(p)) {
                                for (const auto& entry : fs::directory_iterator(p)) {
                                    if (entry.is_directory()) {
                                        music_folders.push_back(entry.path().filename().string());
                                    }
                                }
                                sort(music_folders.begin(), music_folders.end());
                                current_state = STATE_MUSIC_LIST;
                                scroll_offset = 0;
                                samba_error_active = false;
                            } else {
                                samba_error_message = "Cartella non trovata!";
                                samba_error_active = true;
                            }
                        } catch (const fs::filesystem_error& e) {
                            samba_error_message = "Errore FS: " + string(e.what());
                            current_state = STATE_MQTT;
                            samba_error_active = true;
                        }
                    }
                } else if (event.type == SDL_FINGERDOWN && current_state == STATE_PLAYER && touch_y > 200) { // Controlli Player
                    if (touch_x > 70 && touch_x < 120) { // Nuovo pulsante "Uscita Audio"
                        bool is_bt_connected_now;
                        string current_connected_mac;
                        {
                            lock_guard<mutex> lock(bt_status_mutex);
                            is_bt_connected_now = bt_connected;
                            current_connected_mac = bt_connected_mac_address;
                        }
                        if (is_bt_connected_now && !current_connected_mac.empty()) {
                            // Disconnetti Bluetooth
                            system(("bluetoothctl disconnect " + current_connected_mac + " > /dev/null 2>&1 &").c_str());
                        } else if (config_data.contains("last_bt_mac") && !config_data["last_bt_mac"].get<string>().empty()) {
                            // Connetti all'ultimo dispositivo Bluetooth
                            thread(connect_bluetooth_device, config_data["last_bt_mac"].get<string>()).detach();
                        }
                    }
                    else if (touch_x > 130 && touch_x < 180) { // Volume Down
                        bool is_bt; { lock_guard<mutex> lock(bt_status_mutex); is_bt = bt_connected; }
                        change_system_volume(-5, is_bt);
                    }
                    else if (touch_x > 190 && touch_x < 240) system(("echo '{\"command\": [\"playlist-prev\"]}' | socat - UNIX-CONNECT:" + MPV_IPC_PIPE + " > /dev/null 2>&1 &").c_str()); // Previous
                    else if (touch_x > 250 && touch_x < 300) system(("echo '{\"command\": [\"cycle\", \"pause\"]}' | socat - UNIX-CONNECT:" + MPV_IPC_PIPE + " > /dev/null 2>&1 &").c_str()); // Toggle Play/Pause
                    else if (touch_x > 310 && touch_x < 360) system(("echo '{\"command\": [\"playlist-next\"]}' | socat - UNIX-CONNECT:" + MPV_IPC_PIPE + " > /dev/null 2>&1 &").c_str()); // Next
                    else if (touch_x > 370 && touch_x < 420) { // Volume Up
                        bool is_bt; { lock_guard<mutex> lock(bt_status_mutex); is_bt = bt_connected; }
                        change_system_volume(5, is_bt);
                    }
                } else if (event.type == SDL_FINGERDOWN && (current_state == STATE_BLUETOOTH || current_state == STATE_MUSIC_LIST) && touch_x > 380 && touch_y > 270) {
                    // Pulsante NEXT pagina
                    int list_size = (current_state == STATE_BLUETOOTH) ? bluetooth_devices.size() : music_folders.size();
                    int page_step = (current_state == STATE_MUSIC_LIST) ? 5 : 7;
                    scroll_offset += page_step;
                    if (scroll_offset >= list_size) scroll_offset = 0;
                } else if (event.type == SDL_FINGERDOWN && current_state == STATE_BLUETOOTH && touch_y > 70 && touch_y < 280) {
                    // Selezione di un dispositivo Bluetooth
                    lock_guard<mutex> lock(bt_mutex);
                    int idx = scroll_offset + (touch_y - 70) / 30;
                    if (idx >= 0 && idx < (int)bluetooth_devices.size()) {
                        string selected_mac = bluetooth_devices[idx].second;
                        connect_bluetooth_device(selected_mac);
                        
                        // Salva l'ultimo dispositivo connesso nel config
                        config_data["last_bt_mac"] = selected_mac;
                        config = config_data;
                        ofstream o(CONFIG_FILE); o << config_data.dump(4) << endl;

                        current_state = STATE_MQTT; // Torna alla home dopo il comando
                    }
                } else if (event.type == SDL_FINGERDOWN && current_state == STATE_MUSIC_LIST && touch_y > 70 && touch_y < 280) {
                    // Selezione di una cartella dalla lista
                    int idx = scroll_offset + (touch_y - 70) / 40;
                    if (idx >= 0 && idx < (int)music_folders.size()) {
                        fs::path base(config_data["music_path"].get<string>());
                        string folder_path = (base / music_folders[idx]).string();
                        playlist.clear();
                        scan_music_recursive(folder_path);
                        
                        if (!playlist.empty()) {
                            // Shuffle
                            auto rd = random_device {}; 
                            auto rng = default_random_engine { rd() };
                            shuffle(playlist.begin(), playlist.end(), rng);
                            
                            // Avvia MPV in background
                            system("pkill mpv > /dev/null 2>&1"); // Assicurati che non ci siano altri mpv in giro
                           
                            std::remove(MPV_IPC_PIPE.c_str());    // Rimuove il vecchio socket per sbloccare i titoli

                            // Crea un file playlist temporaneo per evitare errori di shell (parentesi, spazi, apici)
                            ofstream pl_file("/tmp/playlist.txt");
                            for(const auto& s : playlist) pl_file << s << "\n";
                            pl_file.close();

                            // Avvia MPV usando la playlist da file e forzando l'audio su ALSA/Bluetooth
                            // NOTA: Se scorrono i titoli, prova a rimuovere '--ao=alsa' o a cambiarlo in '--ao=pulse' 
                            // se hai installato un server audio, altrimenti lascialo vuoto per usare il default di sistema.
                            // Forziamo l'esecuzione come utente 'igino' e puntiamo alla sua sessione audio (XDG_RUNTIME_DIR)
                            // Questo permette a mpv di trovare il server PipeWire/PulseAudio anche se lanciato da sudo.
                            string cmd = "sudo -u igino XDG_RUNTIME_DIR=/run/user/1000 mpv --no-video --shuffle --volume=100 --input-ipc-server=" + MPV_IPC_PIPE + " --playlist=/tmp/playlist.txt > /tmp/mpv.log 2>&1 &";

                            system(cmd.c_str());
                            
                            if (!playlist.empty()) {
                                current_song_title = "Playlist avviata...";
                            }
                            
                            player_start_time = SDL_GetTicks();
                            current_state = STATE_PLAYER;
                        }
                    }
                }
            } else if (event.type == SDL_FINGERUP) {
                touch_x = -1;
                touch_y = -1;
            } else if (event.type == SDL_MOUSEMOTION) {
                if (event.motion.state & SDL_BUTTON_LMASK) {
                    touch_x = event.motion.x;
                    touch_y = event.motion.y;
                }
            } else if (event.type == SDL_MOUSEBUTTONUP) {
                touch_x = -1;
                touch_y = -1;
            }
        }

        // Controllo timeout Screen Saver (15 secondi)
        auto now_check = chrono::steady_clock::now();
        if (!screensaver_active && chrono::duration_cast<chrono::seconds>(now_check - last_interaction).count() >= 15) {
            screensaver_active = true;
        }

        // Aggiornamento Metadati MPV se siamo nel player
        if (current_state == STATE_PLAYER) {
            update_mpv_metadata();
        }

        if (screensaver_active) {
            // --- RENDERING SCREEN SAVER ---
            SDL_FillRect(screen, NULL, SDL_MapRGB(screen->format, 0, 0, 0)); // Sfondo Nero
            
            time_t now_t = time(nullptr);
            struct tm* time_info = localtime(&now_t);
            char time_str[6];
            strftime(time_str, sizeof(time_str), "%H:%M", time_info);

            if (font_large) {
                SDL_Surface* txt_clock = TTF_RenderUTF8_Blended(font_large, time_str, white);
                if (txt_clock) {
                    SDL_Rect r_clock = { (480 - txt_clock->w) / 2, (320 - txt_clock->h) / 2, 0, 0 };
                    SDL_BlitSurface(txt_clock, NULL, screen, &r_clock);
                    SDL_FreeSurface(txt_clock);
                }
            }
        } else {
            // --- RENDERING UI NORMALE ---
            SDL_FillRect(screen, NULL, inverted_colors ? SDL_MapRGB(screen->format, 0, 0, 0) : SDL_MapRGB(screen->format, 255, 255, 255));
            SDL_Color primary_text = inverted_colors ? white : black;

            if (samba_error_active) {
                // Disegna messaggio di errore Samba al centro dello schermo
                SDL_Surface* txt_samba_err = TTF_RenderUTF8_Blended(font_small, samba_error_message.c_str(), red);
                if (txt_samba_err) {
                    SDL_Rect r_err = { (480 - txt_samba_err->w) / 2, (320 - txt_samba_err->h) / 2, 0, 0 };
                    SDL_BlitSurface(txt_samba_err, NULL, screen, &r_err);
                    SDL_FreeSurface(txt_samba_err);
                }
            } else {
                // --- Disegno Pulsanti (Quadrati) ---
                bool is_connected = false;
                {
                    lock_guard<mutex> lock(bt_status_mutex);
                    is_connected = bt_connected;
                }
                
                SDL_Rect btn_home = {10, 0, 50, 50}; SDL_FillRect(screen, &btn_home, SDL_MapRGB(screen->format, 50, 50, 50));
                SDL_Rect btn_bt  = {70, 0, 50, 50};  
                // Colore verde se connesso, blu se disconnesso
                SDL_FillRect(screen, &btn_bt, is_connected ? SDL_MapRGB(screen->format, 0, 200, 0) : SDL_MapRGB(screen->format, 0, 100, 255));
                
                SDL_Rect btn_mus = {130, 0, 50, 50}; SDL_FillRect(screen, &btn_mus, SDL_MapRGB(screen->format, 128, 0, 128));
                SDL_Rect btn_inv = {190, 0, 50, 50}; SDL_FillRect(screen, &btn_inv, SDL_MapRGB(screen->format, 80, 80, 80));
                SDL_Rect btn_cal = {250, 0, 50, 50}; SDL_FillRect(screen, &btn_cal, SDL_MapRGB(screen->format, 255, 165, 0));
                SDL_Rect btn_ciao = {310, 0, 50, 50}; SDL_FillRect(screen, &btn_ciao, SDL_MapRGB(screen->format, 0, 200, 0));
                SDL_Rect btn_reboot = {370, 0, 50, 50}; SDL_FillRect(screen, &btn_reboot, SDL_MapRGB(screen->format, 0, 0, 200));
                SDL_Rect btn_exit = {430, 0, 50, 50}; SDL_FillRect(screen, &btn_exit, SDL_MapRGB(screen->format, 200, 0, 0));
                
                // Disegno Icone Grafiche
                uint32_t white_mapped = SDL_MapRGB(screen->format, 255, 255, 255);
                draw_icon_home(screen, 10, 0, white_mapped);
                draw_icon_bluetooth(screen, 70, 0, white_mapped);

                if (font_small) {
                    const char* labels[] = {"♫", "◐", "⚙", "✉", "↻", "✖"};
                    int pos_labels[] = {130, 190, 250, 310, 370, 430};
                    for(int i=0; i<6; i++) {
                        SDL_Surface* s = TTF_RenderUTF8_Blended(font_small, labels[i], white);
                        if (s) { SDL_Rect r = { pos_labels[i] + (50 - s->w)/2, (50 - s->h)/2, 0, 0 }; SDL_BlitSurface(s, NULL, screen, &r); SDL_FreeSurface(s); }
                    }
                }

                // Prepara testi
                string current_msg;
                { lock_guard<mutex> lock(msg_mutex); current_msg = mqtt_message; }
                
                if (current_state == STATE_MUSIC_LIST && font_small) {
                    // Disegno elenco cartelle musica
                    for (int i = 0; i < 5; ++i) {
                        size_t idx = scroll_offset + i;
                        if (idx >= music_folders.size()) break;
                        int draw_y = 70 + (i * 40);
                        SDL_Surface* f_name = TTF_RenderUTF8_Blended(font_small, ("> " + music_folders[idx]).size() > 25 ? ("> " + music_folders[idx].substr(0,22)+"...").c_str() : ("> " + music_folders[idx]).c_str(), primary_text);
                        if (f_name) { SDL_Rect rf = {20, draw_y, 0, 0}; SDL_BlitSurface(f_name, NULL, screen, &rf); SDL_FreeSurface(f_name); }
                    }
                    // Pulsante NEXT
                    SDL_Rect btn_next = {380, 275, 90, 35};
                    SDL_FillRect(screen, &btn_next, SDL_MapRGB(screen->format, 50, 50, 50));
                    SDL_Surface* s_next = TTF_RenderUTF8_Blended(font_tiny, "NEXT >", white);
                    if (s_next) { SDL_Rect r_next = {380 + (90-s_next->w)/2, 275 + (35-s_next->h)/2, 0, 0}; SDL_BlitSurface(s_next, NULL, screen, &r_next); SDL_FreeSurface(s_next); }

                } else if (current_state == STATE_BLUETOOTH && font_small) {
                    // Disegno elenco dispositivi Bluetooth
                    lock_guard<mutex> lock(bt_mutex);
                    if (bluetooth_scanning) {
                        SDL_Surface* s_scan = TTF_RenderUTF8_Blended(font_tiny, "Scansione in corso...", primary_text);
                        if (s_scan) { SDL_Rect r_s = {30, 80, 0, 0}; SDL_BlitSurface(s_scan, NULL, screen, &r_s); SDL_FreeSurface(s_scan); }
                    } else if (bluetooth_devices.empty()) {
                        SDL_Surface* s_none = TTF_RenderUTF8_Blended(font_tiny, "Nessun dispositivo associato trovato", primary_text);
                        if (s_none) { SDL_Rect r_n = {30, 80, 0, 0}; SDL_BlitSurface(s_none, NULL, screen, &r_n); SDL_FreeSurface(s_none); }
                    } else {
                        for (int i = 0; i < 7; ++i) {
                            size_t idx = scroll_offset + i;
                            if (idx >= bluetooth_devices.size()) break;
                            int draw_y = 70 + (i * 30);
                            SDL_Surface* b_name = TTF_RenderUTF8_Blended(font_tiny, ("> " + bluetooth_devices[idx].first).c_str(), primary_text);
                            if (b_name) { SDL_Rect rb = {20, draw_y, 0, 0}; SDL_BlitSurface(b_name, NULL, screen, &rb); SDL_FreeSurface(b_name); }
                        }
                        // Pulsante NEXT
                        SDL_Rect btn_next = {380, 275, 90, 35};
                        SDL_FillRect(screen, &btn_next, SDL_MapRGB(screen->format, 50, 50, 50));
                        SDL_Surface* s_next = TTF_RenderUTF8_Blended(font_tiny, "NEXT >", white);
                        if (s_next) { SDL_Rect r_next = {380 + (90-s_next->w)/2, 275 + (35-s_next->h)/2, 0, 0}; SDL_BlitSurface(s_next, NULL, screen, &r_next); SDL_FreeSurface(s_next); }
                    }
                } else if (current_state == STATE_PLAYER && font_small) {
                    // Interfaccia Player
                    SDL_Surface* t_auth = TTF_RenderUTF8_Blended(font_tiny, "In riproduzione da:", primary_text);
                    if (t_auth) { SDL_Rect r = {(480-t_auth->w)/2, 80, 0, 0}; SDL_BlitSurface(t_auth, NULL, screen, &r); SDL_FreeSurface(t_auth); }
                    
                    SDL_Color orange = {255, 100, 0, 255};
                    SDL_Surface* t_title = TTF_RenderUTF8_Blended(font_small, current_song_title.c_str(), orange);
                    if (t_title) { SDL_Rect r = {(480-t_title->w)/2, 110, 0, 0}; SDL_BlitSurface(t_title, NULL, screen, &r); SDL_FreeSurface(t_title); }

                    // Barra di avanzamento (Simulata)
                    SDL_Rect bar_bg = {50, 180, 380, 10}; SDL_FillRect(screen, &bar_bg, SDL_MapRGB(screen->format, 100, 100, 100));
                    uint32_t elapsed = (SDL_GetTicks() - player_start_time) / 1000;
                    int progress_w = (elapsed * 380) / 180; // Assumiamo 3 minuti
                    if (progress_w > 380) progress_w = 380;
                    SDL_Rect bar_fg = {50, 180, progress_w, 10}; SDL_FillRect(screen, &bar_fg, SDL_MapRGB(screen->format, 0, 255, 0));
                    
                    // Pulsanti di controllo del player (inclusa la nuova uscita audio)
                    int p_pos[] = {70, 130, 190, 250, 310, 370}; // Output, Minus, Prev, Pause, Next, Plus
                    int p_types[] = {3, -2, -1, 0, 1, 2}; // Tipo 3 per l'icona di uscita audio
                    for(int i=0; i<6; i++) { // Cicla su 6 pulsanti
                        SDL_Rect b = {p_pos[i], 240, 50, 50};
                        SDL_FillRect(screen, &b, (i==2) ? SDL_MapRGB(screen->format, 0, 150, 0) : SDL_MapRGB(screen->format, 50, 50, 50));
                        draw_icon_player(screen, p_types[i], p_pos[i], 240, white_mapped);
                    }

                    // Disegno info uscita audio in basso a sinistra
                    bool is_bt;
                    {
                        lock_guard<mutex> lock(bt_status_mutex);
                        is_bt = bt_connected;
                    }
                    string output_label = "Uscita: " + string(is_bt ? "Bluetooth" : "Jack");
                    int volume_percent = get_current_volume_percentage(is_bt);
                    if (volume_percent != -1) {
                        output_label += " (" + to_string(volume_percent) + "%)";
                    }
                    SDL_Surface* s_out = TTF_RenderUTF8_Blended(font_tiny, output_label.c_str(), primary_text);
                    if (s_out) {
                        SDL_Rect r_out = { 10, 320 - s_out->h - 10, 0, 0 };
                        SDL_BlitSurface(s_out, NULL, screen, &r_out);
                        SDL_FreeSurface(s_out);
                    }
                }

                // Disegno Valore MQTT in basso a sinistra (solo nella home)
                if (current_state == STATE_MQTT && font_tiny) {
                    string display_msg = current_msg;
                    {
                        lock_guard<mutex> lock(bt_status_mutex);
                        if (bt_connected) {
                            display_msg = "[BT: " + bt_connected_name + "] " + display_msg;
                        }
                    }
                    SDL_Surface* txt_val = TTF_RenderUTF8_Blended(font_tiny, display_msg.c_str(), primary_text);
                    if (txt_val) {
                        SDL_Rect r_val = { 10, 320 - txt_val->h - 10, 0, 0 };
                        SDL_BlitSurface(txt_val, NULL, screen, &r_val);
                        SDL_FreeSurface(txt_val);
                    }
                }

                // Disegno Indirizzo IP in basso a destra (solo nella schermata principale MQTT)
                if (current_state == STATE_MQTT && font_tiny) {
                    SDL_Surface* txt_ip = TTF_RenderUTF8_Blended(font_tiny, current_ip.c_str(), primary_text);
                    if (txt_ip) {
                        SDL_Rect r_ip = { 480 - txt_ip->w - 10, 320 - txt_ip->h - 10, 0, 0 };
                        SDL_BlitSurface(txt_ip, NULL, screen, &r_ip);
                        SDL_FreeSurface(txt_ip);
                    }
                }
            }
        }

        // Disegna pallino bianco sul tocco (sopra tutto)
        if (touch_x >= 0 && touch_y >= 0) {
            SDL_Rect r_dot = { touch_x - 5, touch_y - 5, 10, 10 };
            SDL_FillRect(screen, &r_dot, SDL_MapRGB(screen->format, 255, 255, 255));
        }

        // Scrittura su Framebuffer fisico
        lseek(fb_fd, 0, SEEK_SET);
        write(fb_fd, screen->pixels, screen->w * screen->h * 2); 
        
        // Pausa (100ms = 10 FPS)
        SDL_Delay(100);
    }

    // Cleanup
    if (tty_fd != -1) {
        ioctl(tty_fd, KDSETMODE, KD_TEXT);
        const char* reset_seq = "\033[?25h\033[0m\033[2J\033[H";
        write(tty_fd, reset_seq, strlen(reset_seq));
        close(tty_fd);
        system("sudo dmesg -n 7");
    }

    close(fb_fd);
    if (font_large) TTF_CloseFont(font_large);
    if (font_small) TTF_CloseFont(font_small);
    if (font_tiny) TTF_CloseFont(font_tiny);
    if (window) SDL_DestroyWindow(window);
    SDL_FreeSurface(screen);
    TTF_Quit();
    SDL_Quit();

    MQTTClient_disconnect(client, 1000);
    MQTTClient_destroy(&client);

    return 0;
}