#pragma once

// Setup UI language: Russian when the system's display language is Russian, else English, until
// the user picks one with the header button next to the theme toggle (remembered in ui.json as
// "language", see sf::loadLanguagePreference). tr("English text") returns the Russian text when
// Russian is on and the string is in the table below; anything else stays English, so technical
// error messages and paths never break. Keys are the exact English strings used in Main.cpp:
// change both together. This file is UTF-8 (MSVC builds with /utf-8).

#include <JuceHeader.h>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <utility>

namespace sfi18n
{
inline bool& russianFlag()
{
    static bool ru = false;
    return ru;
}

inline bool isRussian() { return russianFlag(); }
inline void setRussian(bool ru) { russianFlag() = ru; }

// English -> Russian. Placeholders {0}, {1}, ... are filled by trf().
inline const std::unordered_map<std::string, const char*>& table()
{
    static const std::unordered_map<std::string, const char*> t {
        // Header / stepper
        { "Setup", "Настройка" },
        { "Install & index", "Установка и индексация" },
        { "Done", "Готово" },
        { "Step {0} of {1}: {2}", u8"Шаг {0} из {1}: {2}" },
        { "Language", "Язык" },
        { "English", u8"Английский" },
        { "Russian", u8"Русский" },
        { "About Serum Finder", "О Serum Finder" },
        { "Switch light / dark theme", "Светлая / тёмная тема" },
        { "Dark theme", u8"Тёмная тема" },
        { "Light theme", u8"Светлая тема" },

        // Setup page
        { "Serum plugins", "Плагины Serum" },
        { "presets are rendered through these", "через них озвучиваются пресеты" },
        { "Preset folders", "Папки с пресетами" },
        { "every preset in them becomes searchable", "по всем пресетам в них можно будет искать" },
        { "Install to", "Куда установить" },
        { "VST3 folders (AU for Logic Pro goes to the matching Components folder)",
          "Папки VST3 (AU для Logic Pro ставится в соответствующую папку Components)" },
        { "VST3 folders: the instrument, and Capture (effect for a track or the master)",
          "Папки VST3: инструмент и Capture (эффект на дорожку или мастер)" },
        { "No preset folders yet - add the folders that contain your .fxp / .SerumPreset files.",
          "Папок с пресетами пока нет. Добавьте папки с файлами .fxp / .SerumPreset." },
        { "If your DAW or Serum Finder is open, close it before installing - leaving it open can cause bugs.",
          "Если открыт DAW или Serum Finder, закройте их перед установкой, иначе возможны ошибки." },
        { "Instrument", "Инструмент" },
        { "Capture (FX)", "Capture (FX)" },
        { "Change", "Изменить" },
        { "Change {0}: {1}", u8"Изменить {0}: {1}" },
        { "Path not set", u8"Путь не задан" },
        { "Path not found", u8"Путь не найден" },
        { "Not found - click Change", "Не найдено, нажмите «Изменить»" },
        { "Missing: ", "Нет файла: " },
        { "Folder not found: ", "Папка не найдена: " },
        { "no presets found", "пресетов нет" },
        { "Preset count unavailable", u8"Количество пресетов пока неизвестно" },
        { "Remove this folder from the library", "Убрать папку из библиотеки" },
        { "Remove folder {0}: {1}", u8"Убрать папку {0}: {1}" },
        { "Use the arrow keys to select a folder and Delete to remove it.",
          u8"Выберите папку стрелками, чтобы убрать её, нажмите Delete." },
        { "+ Add folder", "+ Добавить папку" },
        { "Install", "Установить" },
        { "Installing...", "Установка..." },
        { "Uninstall", "Удалить" },
        { "Force close", "Закрыть всё" },
        { "Force-close any DAW or background Serum Finder process locking the Serum Finder plugins",
          "Принудительно закрыть DAW или фоновый процесс Serum Finder, который держит файлы плагина" },
        { "Allow Python renderer in Windows Defender Controlled Folder Access",
          "Разрешить Python-рендереру доступ в «Контролируемом доступе к папкам» Защитника Windows" },
        { "Prevents Windows Security 'Protected folder access blocked' alerts while Serum indexes presets.",
          "Чтобы Безопасность Windows не показывала «Доступ к защищённой папке заблокирован» во время индексации." },
        { "Set up Python first (see the banner above)", "Сначала установите Python (см. блок выше)" },
        { "Add a preset folder before installing.", u8"Перед установкой добавьте папку с пресетами." },
        { "{0} presets", "Пресетов: {0}" },
        { " \xc2\xb7 already indexed", " \xc2\xb7 уже проиндексированы" },
        { " \xc2\xb7 {0} new \xc2\xb7 indexing ~{1}", " \xc2\xb7 новых: {0} \xc2\xb7 индексация ~{1}" },
        { " \xc2\xb7 first indexing ~{0}", " \xc2\xb7 первая индексация ~{0}" },
        { "{0} min", "{0} мин" },
        { "{0} h {1} min", "{0} ч {1} мин" },
        { "Add a preset folder", "Добавить папку с пресетами" },
        { "Select the VST3 folder for Serum Finder (instrument)", "Папка VST3 для Serum Finder (инструмент)" },
        { "Select the VST3 folder for Serum Finder Capture (mixer effect)", "Папка VST3 для Serum Finder Capture (эффект)" },

        // Python banner
        { "Checking Python environment...", "Проверяю Python..." },
        { "Installing Serum Finder components...", "Устанавливаю компоненты Serum Finder..." },
        { "Installing Python...", "Устанавливаю Python..." },
        { "Install components", "Установить компоненты" },
        { "Install Python 3.12", "Установить Python 3.12" },
        { "Get Python 3.12", "Скачать Python 3.12" },
        { "Check again", "Проверить снова" },
        { "Try again", "Повторить" },
        { "Python and all components found.", "Python и все компоненты найдены." },
        { "Python environment is ready.", "Python готов к работе." },
        { "Python found. Serum Finder's components still need to be installed.",
          "Python найден. Осталось установить компоненты Serum Finder." },
        { "Downloads Python 3.12 just for Serum Finder (about 22 MB). No password needed.",
          "Скачает Python 3.12 только для Serum Finder (около 22 МБ). Пароль не нужен." },
        { "Downloading Python 3.12 for Serum Finder (about 22 MB)...",
          "Скачиваю Python 3.12 для Serum Finder (около 22 МБ)..." },
        { "Could not download Python 3.12. Check the internet connection and press Install Python 3.12 again.",
          "Не удалось скачать Python 3.12. Проверьте интернет и снова нажмите «Установить Python 3.12»." },
        { "The downloaded Python 3.12 is damaged (checksum mismatch). Press Install Python 3.12 again.",
          "Скачанный Python 3.12 повреждён (не совпала контрольная сумма). Снова нажмите «Установить Python 3.12»." },
        { "Unpacking Python 3.12...", "Распаковываю Python 3.12..." },
        { "Could not unpack Python 3.12.", "Не удалось распаковать Python 3.12." },
        { "The downloaded Python 3.12 does not start on this Mac.", "Скачанный Python 3.12 не запускается на этом Mac." },
        { "Python 3.12 installed.", "Python 3.12 установлен." },
        { "Installs per-user, no admin needed. Or get it from python.org and press Check again.",
          "Ставится для текущего пользователя, права администратора не нужны. Или скачайте с python.org и нажмите «Проверить снова»." },
        { "Install Python 3.12 (3.10-3.14 work) and its venv module (python3-venv) with your package manager, then press Check again.",
          "Установите Python 3.12 (подходят 3.10–3.14) и модуль venv (python3-venv) менеджером пакетов, затем нажмите «Проверить снова»." },
        { "Could not create the Python environment.", "Не удалось создать окружение Python." },
        { "Installing Python 3.12 with winget (this can take a few minutes)...",
          "Устанавливаю Python 3.12 через winget (это займёт несколько минут)..." },
        { "Trying Windows Python launcher (py install 3.12)...", "Пробую установщик Python для Windows (py install 3.12)..." },
        { "Creating Python environment...", "Создаю окружение Python..." },
        { "Checking Python components...", "Проверяю компоненты Python..." },
        { "Installing components (numpy, librosa, torch, DawDreamer...). First time can take 5-15 minutes.",
          "Устанавливаю компоненты (numpy, librosa, torch, DawDreamer...). В первый раз это 5–15 минут." },
        { "Installing components failed", "Не удалось установить компоненты" },
        { "Components installed, but Python cannot import them.", "Компоненты установлены, но Python не может их загрузить." },

        // Index page
        { "Indexing your presets", "Индексация пресетов" },
        { "Indexing paused", "Индексация на паузе" },
        { "Every preset is played once through your Serum and fingerprinted, so the plugin can match "
          "sounds instantly later. It all runs on this computer.",
          "Каждый пресет один раз проигрывается через ваш Serum и получает «отпечаток», чтобы потом плагин "
          "находил похожие звуки мгновенно. Всё происходит на этом компьютере." },
        { "Keep this window open while indexing runs.", "Не закрывайте это окно, пока идёт индексация." },
        { "You can change the speed at any time, even now. Or close Setup: the plugin already finds the "
          "presets indexed so far, and running Setup again indexes the rest.",
          "Скорость можно поменять в любой момент, прямо сейчас. Или закройте установщик: уже проиндексированные "
          "пресеты плагин находит, а остальные доиндексируются при следующем запуске установщика." },
        { "Plugin installed", "Плагин установлен" },
        { "Index presets", "Индексация пресетов" },
        { "Scanning preset folders...", "Ищу пресеты в папках..." },
        { "{0} of {1} indexed", "Проиндексировано {0} из {1}" },
        { " \xc2\xb7 {0} could not be rendered", " \xc2\xb7 не удалось озвучить: {0}" },
        { "Ready to use in any VST3 / AU DAW", "Можно пользоваться в любом DAW с VST3 / AU" },
        { "Ready to use in any VST3 DAW", "Можно пользоваться в любом DAW с VST3" },
        { "Paused", "Пауза" },
        { "Pausing\xe2\x80\xa6", "Ставлю на паузу\xe2\x80\xa6" },
        { "Pausing\xe2\x80\xa6 stopping the presets in progress.", "Ставлю на паузу\xe2\x80\xa6 дожидаюсь пресетов в работе." },
        { "Indexing is paused. Progress is saved \xe2\x80\x94 press Resume to continue.",
          "Индексация на паузе. Прогресс сохранён \xe2\x80\x94 нажмите «Продолжить»." },
        { "Pause", "Пауза" },
        { "Resume", "Продолжить" },
        { "Continue anyway", "Пропустить остальное" },
        { "Close and finish later", "Закрыть и доделать потом" },
        { "Stop indexing and use the plugin with the presets indexed so far",
          "Остановить индексацию и пользоваться плагином с уже готовыми пресетами" },
        { "about {0} left", "осталось около {0}" },
        { "estimating time...", "оцениваю время..." },
        { "almost done, saving the index...", "почти готово, сохраняю индекс..." },
        { "Installed to ", "Установлено в " },
        { "desktop app on the Desktop and in the Start menu", "приложение на Рабочем столе и в меню «Пуск»" },
        { "desktop app in your applications menu", "приложение в меню приложений" },
        { "Serum Finder Capture not in this build", "Serum Finder Capture нет в этой сборке" },

        // Indexing speed
        { "Indexing speed", "Скорость индексации" },
        { "Indexing speed: {0}", u8"Скорость индексации: {0}" },
        { "selected", u8"выбрано" },
        { "affects whether you can use your PC meanwhile", "влияет на то, можно ли пользоваться компьютером" },
        { "Maximum", "Максимум" },
        { "Almost max", "Почти максимум" },
        { "Half", "Половина" },
        { "How the speed is chosen", "Как выбирается скорость" },
        { "Fastest. The computer is hard to use meanwhile: best overnight.",
          "Быстрее всего. Компьютером в это время пользоваться трудно: лучше на ночь." },
        { "Fast. Video, browser and chats still work, nothing heavier.",
          "Быстро. Видео, браузер и мессенджеры работают, что-то тяжелее уже нет." },
        { "Slower, but you can keep working: the DAW stays responsive.",
          "Медленнее, зато можно спокойно работать: DAW не тормозит." },
        { "now {0} parallel workers", "сейчас параллельно: {0}" },
        { "applies from the next batch", "применится со следующей партии" },
        { "Indexing plays every preset in its own copy of Serum (a \"worker\"). More workers at once = faster, "
          "but more CPU and RAM. Before every batch of presets Serum Finder checks the free RAM and starts as many "
          "workers as the chosen mode allows: the smaller of the CPU and the RAM limit.",
          "Индексация проигрывает каждый пресет в отдельной копии Serum («воркер»). Чем больше воркеров сразу, тем "
          "быстрее, но тем больше нагрузка на процессор и память. Перед каждой партией пресетов Serum Finder смотрит, "
          "сколько свободно памяти, и запускает столько воркеров, сколько разрешает режим: меньшее из ограничений по "
          "процессору и по памяти." },
        { "This PC: {0} threads, {1} GB RAM. One worker needs about 0.9 GB with Serum 1 and up to 2.5 GB with Serum 2 "
          "(measured while indexing).",
          "Этот компьютер: потоков {0}, памяти {1} ГБ. Одному воркеру нужно около 0,9 ГБ с Serum 1 и до 2,5 ГБ с Serum 2 "
          "(уточняется во время индексации)." },
        { "Maximum: threads - 1 = {0} workers, keeps {1} GB RAM free. Fastest; the computer is hard to use meanwhile. "
          "Good for overnight.",
          "Максимум: потоки − 1 = {0} воркеров, свободными остаются {1} ГБ памяти. Быстрее всего; пользоваться "
          "компьютером в это время трудно. Подходит на ночь." },
        { "Almost max (default): {0} workers (threads - {1}), keeps {2} GB RAM free. Video, browser and chats still "
          "work, nothing heavier.",
          "Почти максимум (по умолчанию): {0} воркеров (потоки − {1}), свободными остаются {2} ГБ памяти. Видео, браузер "
          "и мессенджеры работают, что-то тяжелее уже нет." },
        { "Half: half the threads = {0} workers, and at most half of the free RAM (at least {1} GB stays free). "
          "Slower, but you can keep working; the DAW stays responsive.",
          "Половина: половина потоков = {0} воркеров и не больше половины свободной памяти (свободными остаются минимум "
          "{1} ГБ). Медленнее, зато можно работать, DAW не тормозит." },
        { "You can switch the speed at any time; it applies from the next batch (a few seconds). You can also close "
          "Setup now and index the rest later: run Setup again and it continues where it stopped.",
          "Скорость можно менять в любой момент, она применится со следующей партии (через несколько секунд). Можно и "
          "закрыть установщик сейчас, а остальное доиндексировать позже: запустите его снова, и он продолжит с того же "
          "места." },
        { "Got it", "Понятно" },

        // Done page
        { "Installation complete.", u8"Установка завершена." },
        { "Indexing complete.", u8"Индексация завершена." },
        { "Serum Finder is ready", "Serum Finder готов" },
        { "{0} of {1} presets indexed", "Проиндексировано {0} из {1} пресетов" },
        { "the plugin searches only these for now", "пока плагин ищет только среди них" },
        { "{0} presets indexed", "Проиндексировано пресетов: {0}" },
        { "{0} skipped (silent or failed to render)", "пропущено {0} (тишина или ошибка рендера)" },
        { "Open your DAW (Logic Pro, Ableton, FL Studio, Reaper, Cubase, etc.) and rescan plugins if needed.",
          "Откройте DAW (Logic Pro, Ableton, FL Studio, Reaper, Cubase и т. д.) и при необходимости пересканируйте плагины." },
        { "Load \"Serum Finder\" as an AU or VST3 instrument.", "Загрузите «Serum Finder» как инструмент AU или VST3." },
        { "Open your DAW (FL Studio, Ableton, Reaper, Cubase, Studio One, etc.) and scan for new VST3 plugins.",
          "Откройте DAW (FL Studio, Ableton, Reaper, Cubase, Studio One и т. д.) и найдите новые VST3-плагины." },
        { "Load \"Serum Finder\" as a VST3 instrument (e.g. Channel Rack or Instrument track).",
          "Загрузите «Serum Finder» как VST3-инструмент (например, в Channel Rack или на инструментальную дорожку)." },
        { "Open your DAW (Bitwig, Reaper, Ardour, Renoise, etc.) and rescan VST3 plugins.",
          "Откройте DAW (Bitwig, Reaper, Ardour, Renoise и т. д.) и пересканируйте VST3-плагины." },
        { "Load \"Serum Finder\" as a VST3 instrument on an instrument track.",
          "Загрузите «Serum Finder» как VST3-инструмент на инструментальную дорожку." },
        { "Drop any sample into it and drag a matching preset straight into Serum.",
          "Перетащите в него любой сэмпл, а подходящий пресет перетащите прямо в Serum." },
        { "Sound in your mix? Put \"Serum Finder Capture\" on it and press Record.",
          "Звук уже в миксе? Поставьте на него «Serum Finder Capture» и нажмите Record." },
        { "No DAW open? Start the Serum Finder app from Applications or Launchpad.",
          "Без DAW? Запустите приложение Serum Finder из «Программ» или Launchpad." },
        { "No DAW open? Start the Serum Finder app from the Desktop or the Start menu.",
          "Без DAW? Запустите приложение Serum Finder с Рабочего стола или из меню «Пуск»." },
        { "No DAW open? Start Serum Finder from your applications menu.", "Без DAW? Запустите Serum Finder из меню приложений." },
        { "New presets later? Run this setup again - only new ones get indexed.",
          "Появились новые пресеты? Запустите установщик снова: проиндексируются только новые." },
        { "News and updates: click the logo at the top, then Telegram Channel.",
          "Новости и обновления: нажмите на логотип вверху, затем Telegram Channel." },
        { "Finish", "Завершить" },

        // Dialogs
        { "Cancel", u8"Отмена" },
        { "Force close running processes?", u8"Завершить запущенные процессы?" },
        { "No locking applications were detected.", u8"Приложения, блокирующие файлы, не обнаружены." },
        { "Running applications: {0}.\n\nUnsaved projects in these applications will be lost.",
          u8"Запущенные приложения: {0}.\n\nНесохранённые проекты в этих приложениях будут потеряны." },
        { "\n\nSerum Finder background services will also be stopped.",
          u8"\n\nФоновые службы Serum Finder также будут остановлены." },
        { "Uninstall Serum Finder?", u8"Удалить Serum Finder?" },
        { "This removes the installed Serum Finder plugin files, desktop app, and its local components. "
          "Your preset index will be kept.",
          u8"Будут удалены установленные файлы плагинов Serum Finder, настольное приложение и его локальные компоненты. "
          u8"Индекс пресетов будет сохранён." },
        { "Setup is still installing components", "Установщик ещё ставит компоненты" },
        { "Closing now stops the Python setup. You can run it again next time.",
          "Если закрыть сейчас, установка Python прервётся. Её можно запустить снова в следующий раз." },
        { "Keep installing", "Продолжить установку" },
        { "Close anyway", "Всё равно закрыть" },
        { "Indexing isn't finished", "Индексация не закончена" },
        { "Only {0} of {1} presets are indexed so far. The plugin won't find the others until indexing completes.\n\n"
          "You can resume later by running this setup again.",
          "Пока проиндексировано только {0} из {1} пресетов. Остальные плагин не найдёт, пока индексация не закончится.\n\n"
          "Продолжить можно позже: просто запустите установщик снова." },
        { "Keep indexing", "Продолжить индексацию" },
        { "Continue without the rest?", "Продолжить без остальных?" },
        { "Only {0} of {1} presets are indexed. ", "Проиндексировано только {0} из {1} пресетов. " },
        { "Indexing hasn't finished. ", "Индексация не закончена. " },
        { "The plugin will search only among the presets indexed so far.\n\n"
          "To add the rest (or new preset folders) later, just run this setup again - it picks up where it left off.",
          "Плагин будет искать только среди уже проиндексированных пресетов.\n\n"
          "Чтобы добавить остальные (или новые папки), просто запустите установщик снова: он продолжит с того же места." },
        { "Uninstalled", "Удалено" },
        { "Uninstall failed", "Не удалось удалить" },
        { "\n\nYour preset index in the project folder was kept.", "\n\nИндекс пресетов в папке программы сохранён." },
        { "OK", "OK" },
        { "The Serum Finder plugins are in use. Close your DAW or click Force close.",
          "Плагины Serum Finder сейчас заняты. Закройте DAW или нажмите «Закрыть всё»." },
        { "The Serum Finder plugins are in use. Please close your DAW and try again.",
          "Плагины Serum Finder сейчас заняты. Закройте DAW и попробуйте снова." },
        { "The administrator prompt was cancelled.", "Запрос прав администратора отменён." },
    };
    return t;
}

inline juce::String tr(const char* en)
{
    if (isRussian())
        if (const auto it = table().find(en); it != table().end())
            return juce::String::fromUTF8(it->second);
    return juce::String::fromUTF8(en);
}

inline juce::String trf(const char* en, std::initializer_list<juce::String> args)
{
    auto s = tr(en);
    int i = 0;
    for (const auto& a : args)
        s = s.replace("{" + juce::String(i++) + "}", a);
    return s;
}

// Messages built from several pieces (e.g. "Installed to X · desktop app on the Desktop ...", or
// a status line from the Python job): the whole string if it is in the table, else every known
// fragment replaced. Paths and numbers stay as they are.
inline juce::String trMessage(const juce::String& en)
{
    if (!isRussian() || en.isEmpty())
        return en;
    if (const auto it = table().find(en.toStdString()); it != table().end())
        return juce::String::fromUTF8(it->second);
    auto s = en;
    for (const char* frag : { "Installed to ", "desktop app on the Desktop and in the Start menu",
                              "desktop app in your applications menu", "Serum Finder Capture not in this build",
                              "Installing components failed", "Components installed, but Python cannot import them." })
        if (s.contains(juce::String::fromUTF8(frag)))
            s = s.replace(juce::String::fromUTF8(frag), tr(frag));
    return s;
}
} // namespace sfi18n
