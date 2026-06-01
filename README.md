# Лабораторная работа: многопоточность на C++20

Консольная программа моделирует обменный пункт, где клиенты покупают и продают жетоны. Есть общий поток генерации клиентов, общая очередь, несколько касс в отдельных потоках, поток монитора и поток очистки очереди.

## Что нужно для запуска

Нужен компилятор C++20. На Windows удобно использовать MSYS2 UCRT64.

Установка компилятора в MSYS2 UCRT64:

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-gcc
```

Проверка:

```bash
g++ --version
```

## Запуск в MSYS2 UCRT64

Перейти в папку проекта:

```bash
cd /c/Users/MaXiM/Documents/GitHub/lastParadigmi
```

Собрать программу:

```bash
g++ -std=c++20 -finput-charset=UTF-8 -fexec-charset=UTF-8 main.cpp -o app.exe
```

Запустить:

```bash
./app.exe
```

Если русский текст отображается некорректно:

```bash
chcp.com 65001
./app.exe
```

## Запуск в PowerShell

Если `g++` добавлен в `PATH`:

```powershell
cd "C:\Users\MaXiM\Documents\GitHub\lastParadigmi"
g++ -std=c++20 -finput-charset=UTF-8 -fexec-charset=UTF-8 main.cpp -o app.exe
.\app.exe
```

Если `g++` не добавлен в `PATH`, можно указать полный путь:

```powershell
cd "C:\Users\MaXiM\Documents\GitHub\lastParadigmi"
& "C:\msys64\ucrt64\bin\g++.exe" -std=c++20 -finput-charset=UTF-8 -fexec-charset=UTF-8 main.cpp -o app.exe
.\app.exe
```

## Пример проверки

После запуска программа попросит ввести:

```text
Введите максимальный размер общей очереди: 3
Введите количество касс: 2
```

Можно ввести, например:

```text
3
2
```

Дальше в консоли будут появляться сообщения:

- генератор добавляет клиентов;
- кассы выполняют обмены;
- очистка удаляет клиентов, если очередь заполнена и обмен невозможен;
- монитор раз в секунду выводит состояние очереди.

Остановить программу:

```text
Ctrl+C
```

После остановки программа корректно завершает все потоки и выводит итоговую статистику.

## Альтернативная команда для Linux

```bash
g++ -std=c++20 -pthread main.cpp -o app
./app
```

