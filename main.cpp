#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <deque>
#include <iostream>
#include <limits>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#include <windows.h>
#endif

using namespace std;
using namespace std::chrono;

enum class Operation { Buy, Sell };

struct Client {
    int id;
    Operation operation;
    int tokens;
    bool reserved = false;
};

deque<Client> clientQueue;
mutex queueMutex;
condition_variable queueCv;

// Отдельный mutex нужен, чтобы сообщения из разных потоков не перемешивались.
mutex coutMutex;

atomic<bool> stopRequested = false;
atomic<bool> cleanerRunning = false;

atomic<int> nextClientId = 1;
atomic<int> successfulExchanges = 0;
atomic<int> removedClients = 0;
atomic<long long> totalIdleTimeMs = 0;

int maxQueueSize = 0;
int cashierCount = 0;
vector<long long> cashierActiveTimeMs;

mutex cleanerThreadsMutex;
vector<thread> cleanerThreads;

string operationToString(Operation operation) {
    return operation == Operation::Buy ? "покупка" : "продажа";
}

Operation oppositeOperation(Operation operation) {
    return operation == Operation::Buy ? Operation::Sell : Operation::Buy;
}

void safePrint(const string& text) {
    lock_guard<mutex> lock(coutMutex);
    cout << text << endl;
}

void handleSignal(int) {
    // В обработчике Ctrl+C только ставим флаг. Писать в cout отсюда нельзя.
    stopRequested = true;
}

int readPositiveInt(const string& prompt) {
    while (true) {
        {
            lock_guard<mutex> lock(coutMutex);
            cout << prompt;
        }

        int value = 0;
        if (cin >> value && value > 0) {
            return value;
        }

        cin.clear();
        cin.ignore(numeric_limits<streamsize>::max(), '\n');
        safePrint("Введите положительное целое число.");
    }
}

bool containsId(const vector<int>& ids, int id) {
    return find(ids.begin(), ids.end(), id) != ids.end();
}

bool hasUnreservedClientLocked() {
    return any_of(clientQueue.begin(), clientQueue.end(), [](const Client& client) {
        return !client.reserved;
    });
}

int findFirstUnreservedClientLocked() {
    for (size_t i = 0; i < clientQueue.size(); ++i) {
        if (!clientQueue[i].reserved) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int findNextUnreservedClientLocked(size_t startIndex) {
    for (size_t i = startIndex; i < clientQueue.size(); ++i) {
        if (!clientQueue[i].reserved) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Рекурсивно ищем набор клиентов противоположного типа с нужной суммой жетонов.
// Функция вызывается только при захваченном queueMutex.
bool findPartnersRecursiveLocked(size_t startIndex,
                                 Operation neededOperation,
                                 int remainingTokens,
                                 vector<int>& partnerIds) {
    if (remainingTokens == 0) {
        return true;
    }

    for (size_t i = startIndex; i < clientQueue.size(); ++i) {
        Client& candidate = clientQueue[i];

        if (candidate.reserved ||
            candidate.operation != neededOperation ||
            candidate.tokens > remainingTokens) {
            continue;
        }

        // Резервируем клиента на время попытки. Если ветка не подошла, снимем резерв.
        candidate.reserved = true;
        partnerIds.push_back(candidate.id);

        if (findPartnersRecursiveLocked(i + 1,
                                        neededOperation,
                                        remainingTokens - candidate.tokens,
                                        partnerIds)) {
            return true;
        }

        partnerIds.pop_back();
        candidate.reserved = false;
    }

    return false;
}

// Чистая проверка: можно ли собрать сумму, не меняя reserved.
// Функция вызывается только при захваченном queueMutex.
bool canBuildSumLocked(size_t startIndex,
                       Operation neededOperation,
                       int remainingTokens,
                       int skippedClientId) {
    if (remainingTokens == 0) {
        return true;
    }

    for (size_t i = startIndex; i < clientQueue.size(); ++i) {
        const Client& candidate = clientQueue[i];

        if (candidate.id == skippedClientId ||
            candidate.reserved ||
            candidate.operation != neededOperation ||
            candidate.tokens > remainingTokens) {
            continue;
        }

        if (canBuildSumLocked(i + 1,
                              neededOperation,
                              remainingTokens - candidate.tokens,
                              skippedClientId)) {
            return true;
        }
    }

    return false;
}

// Проверяет, может ли сейчас выполниться хотя бы один обмен.
// Зарезервированные клиенты не учитываются, потому что их уже заняли другие кассы.
bool canAnyExchangeLocked() {
    for (const Client& mainClient : clientQueue) {
        if (mainClient.reserved) {
            continue;
        }

        if (canBuildSumLocked(0,
                              oppositeOperation(mainClient.operation),
                              mainClient.tokens,
                              mainClient.id)) {
            return true;
        }
    }

    return false;
}

void cleanerThreadFunction() {
    safePrint("[Очистка] поток очистки запущен.");

    int removedNow = 0;

    {
        lock_guard<mutex> lock(queueMutex);

        const size_t oldSize = clientQueue.size();
        clientQueue.erase(remove_if(clientQueue.begin(), clientQueue.end(),
                                    [](const Client& client) {
                                        return !client.reserved;
                                    }),
                          clientQueue.end());

        removedNow = static_cast<int>(oldSize - clientQueue.size());
        removedClients.fetch_add(removedNow);
    }

    queueCv.notify_all();

    {
        ostringstream out;
        out << "[Очистка] удалено клиентов: " << removedNow << ".";
        safePrint(out.str());
    }

    cleanerRunning = false;
    queueCv.notify_all();

    safePrint("[Очистка] поток очистки остановлен.");
}

void tryStartCleanerThread() {
    if (stopRequested) {
        return;
    }

    bool expected = false;
    if (!cleanerRunning.compare_exchange_strong(expected, true)) {
        return;
    }

    lock_guard<mutex> lock(cleanerThreadsMutex);
    cleanerThreads.emplace_back(cleanerThreadFunction);
}

void generatorThreadFunction() {
    mt19937 generator(random_device{}());
    uniform_int_distribution<int> operationDist(0, 1);
    uniform_int_distribution<int> tokenDist(0, 2);
    uniform_int_distribution<int> delayDist(100, 350);

    const vector<int> tokenOptions = {2, 6, 12};

    while (!stopRequested) {
        this_thread::sleep_for(milliseconds(delayDist(generator)));

        unique_lock<mutex> lock(queueMutex);

        // condition_variable всегда используется с предикатом:
        // так поток не ошибется при ложном пробуждении.
        queueCv.wait_for(lock, milliseconds(200), [] {
            return stopRequested.load() ||
                   clientQueue.size() < static_cast<size_t>(maxQueueSize);
        });

        if (stopRequested) {
            break;
        }

        if (clientQueue.size() >= static_cast<size_t>(maxQueueSize)) {
            continue;
        }

        Client client;
        client.id = nextClientId++;
        client.operation = operationDist(generator) == 0 ? Operation::Buy : Operation::Sell;
        client.tokens = tokenOptions[tokenDist(generator)];

        clientQueue.push_back(client);

        ostringstream out;
        out << "[Генератор] клиент #" << client.id
            << ": " << operationToString(client.operation)
            << ", " << client.tokens << " жет.";
        const string message = out.str();

        lock.unlock();
        queueCv.notify_all();
        safePrint(message);
    }

    safePrint("[Генератор] поток генератора остановлен.");
}

void cashierThreadFunction(int cashierNumber) {
    mt19937 generator(random_device{}() + cashierNumber);
    uniform_int_distribution<int> processingDist(150, 500);

    while (!stopRequested) {
        bool exchangeFound = false;
        bool failedBecauseNoPartners = false;
        bool shouldStartCleaner = false;
        bool shouldNotify = false;

        int mainClientId = 0;
        int mainClientTokens = 0;
        Operation mainClientOperation = Operation::Buy;
        vector<int> partnerIds;

        const auto idleStart = steady_clock::now();

        {
            unique_lock<mutex> lock(queueMutex);

            queueCv.wait_for(lock, milliseconds(100), [] {
                return stopRequested.load() || hasUnreservedClientLocked();
            });

            if (stopRequested) {
                break;
            }

            size_t searchStart = 0;

            while (true) {
                const int mainIndex = findNextUnreservedClientLocked(searchStart);
                if (mainIndex == -1) {
                    break;
                }

                Client& mainClient = clientQueue[mainIndex];
                mainClient.reserved = true;

                mainClientId = mainClient.id;
                mainClientTokens = mainClient.tokens;
                mainClientOperation = mainClient.operation;
                partnerIds.clear();

                exchangeFound = findPartnersRecursiveLocked(0,
                                                            oppositeOperation(mainClient.operation),
                                                            mainClient.tokens,
                                                            partnerIds);

                if (exchangeFound) {
                    vector<int> idsToRemove = partnerIds;
                    idsToRemove.push_back(mainClientId);

                    clientQueue.erase(remove_if(clientQueue.begin(), clientQueue.end(),
                                                [&idsToRemove](const Client& client) {
                                                    return containsId(idsToRemove, client.id);
                                                }),
                                      clientQueue.end());

                    shouldNotify = true;
                    break;
                }

                mainClient.reserved = false;
                failedBecauseNoPartners = true;
                shouldNotify = true;
                searchStart = static_cast<size_t>(mainIndex) + 1;
            }

            if (!exchangeFound && failedBecauseNoPartners &&
                clientQueue.size() >= static_cast<size_t>(maxQueueSize) &&
                !canAnyExchangeLocked()) {
                shouldStartCleaner = true;
            }
        }

        if (shouldNotify) {
            queueCv.notify_all();
        }

        if (exchangeFound) {
            const int processingMs = processingDist(generator);

            {
                ostringstream out;
                out << "[Касса " << cashierNumber << "] обмен: основной клиент #"
                    << mainClientId << " (" << operationToString(mainClientOperation)
                    << ", " << mainClientTokens << " жет.), партнеры:";

                for (int id : partnerIds) {
                    out << " #" << id;
                }

                out << ". Обработка " << processingMs << " мс.";
                safePrint(out.str());
            }

            const auto activeStart = steady_clock::now();
            this_thread::sleep_for(milliseconds(processingMs));
            const auto activeFinish = steady_clock::now();

            cashierActiveTimeMs[cashierNumber - 1] +=
                duration_cast<milliseconds>(activeFinish - activeStart).count();

            successfulExchanges.fetch_add(1);
        } else if (failedBecauseNoPartners) {
            if (shouldStartCleaner) {
                tryStartCleanerThread();
            }

            this_thread::sleep_for(milliseconds(80));

            const auto idleFinish = steady_clock::now();
            totalIdleTimeMs.fetch_add(
                duration_cast<milliseconds>(idleFinish - idleStart).count());
        }
    }

    {
        ostringstream out;
        out << "[Касса " << cashierNumber << "] поток кассы остановлен.";
        safePrint(out.str());
    }
}

void monitorThreadFunction() {
    while (!stopRequested) {
        for (int i = 0; i < 10 && !stopRequested; ++i) {
            this_thread::sleep_for(milliseconds(100));
        }

        if (stopRequested) {
            break;
        }

        int buy2 = 0;
        int buy6 = 0;
        int buy12 = 0;
        int sell2 = 0;
        int sell6 = 0;
        int sell12 = 0;
        int reservedCount = 0;
        size_t queueSize = 0;

        {
            lock_guard<mutex> lock(queueMutex);
            queueSize = clientQueue.size();

            for (const Client& client : clientQueue) {
                if (client.reserved) {
                    ++reservedCount;
                }

                if (client.operation == Operation::Buy) {
                    if (client.tokens == 2) {
                        ++buy2;
                    } else if (client.tokens == 6) {
                        ++buy6;
                    } else {
                        ++buy12;
                    }
                } else {
                    if (client.tokens == 2) {
                        ++sell2;
                    } else if (client.tokens == 6) {
                        ++sell6;
                    } else {
                        ++sell12;
                    }
                }
            }
        }

        ostringstream out;
        out << "[Монитор] очередь: " << queueSize << "/" << maxQueueSize
            << ", покупка 2/6/12: " << buy2 << "/" << buy6 << "/" << buy12
            << ", продажа 2/6/12: " << sell2 << "/" << sell6 << "/" << sell12
            << ", reserved: " << reservedCount
            << ", обменов: " << successfulExchanges.load()
            << ", удалено: " << removedClients.load() << ".";

        safePrint(out.str());
    }

    safePrint("[Монитор] поток монитора остановлен.");
}

void joinCleanerThreads() {
    lock_guard<mutex> lock(cleanerThreadsMutex);

    for (thread& cleanerThread : cleanerThreads) {
        if (cleanerThread.joinable()) {
            cleanerThread.join();
        }
    }
}

void printFinalStatistics() {
    ostringstream out;

    out << "\n========== Итоговая статистика ==========\n";
    out << "Общее время простоя касс из-за невозможности подобрать партнеров: "
        << totalIdleTimeMs.load() << " мс\n";

    for (int i = 0; i < cashierCount; ++i) {
        out << "Активная обработка кассы " << (i + 1) << ": "
            << cashierActiveTimeMs[i] << " мс\n";
    }

    out << "Успешно выполнено обменов: " << successfulExchanges.load() << "\n";
    out << "Удалено клиентов при очистке очереди: " << removedClients.load() << "\n";
    out << "=========================================";

    safePrint(out.str());
}

int main() {
#ifdef _WIN32
    // В Windows включаем UTF-8 для корректного вывода русского текста в консоль.
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);
#endif

    signal(SIGINT, handleSignal);

    maxQueueSize = readPositiveInt("Введите максимальный размер общей очереди: ");
    cashierCount = readPositiveInt("Введите количество касс: ");
    cashierActiveTimeMs.assign(cashierCount, 0);

    safePrint("\nПрограмма запущена. Для остановки нажмите Ctrl+C.\n");

    thread generatorThread(generatorThreadFunction);

    vector<thread> cashierThreads;
    for (int i = 1; i <= cashierCount; ++i) {
        cashierThreads.emplace_back(cashierThreadFunction, i);
    }

    thread monitorThread(monitorThreadFunction);

    while (!stopRequested) {
        this_thread::sleep_for(milliseconds(100));
    }

    safePrint("\nПолучен сигнал остановки. Завершаем потоки...");
    queueCv.notify_all();

    if (generatorThread.joinable()) {
        generatorThread.join();
    }

    for (thread& cashierThread : cashierThreads) {
        if (cashierThread.joinable()) {
            cashierThread.join();
        }
    }

    if (monitorThread.joinable()) {
        monitorThread.join();
    }

    joinCleanerThreads();
    printFinalStatistics();

    return 0;
}
