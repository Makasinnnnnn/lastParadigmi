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
mutex queueMutex;//защита от одновременного изименения разными потоками
condition_variable queueCv;

mutex coutMutex;//зашита от некоректного вывода в консоль разными потоками

atomic<bool> stopRequested = false;//флаги для остановки потоков и контроля очистки
atomic<bool> cleanerRunning = false;
//атомик чтобы разные потоки не нарушали данные 
atomic<int> nextClientId = 1;
atomic<int> successfulExchanges = 0;
atomic<int> removedClients = 0;
atomic<long long> totalIdleTimeMs = 0;
//пользовательские переменные
int maxQueueSize = 0;
int cashierCount = 0;

vector<long long> cashierActiveTimeMs;//сколько секунд касса обрабатывала заявки

mutex cleanerThreadsMutex;//защита вектора потоков клинеров 
vector<thread> cleanerThreads;//потоки клинеры 

Operation oppositeOperation(Operation operation) {//противоположная операция
    return operation == Operation::Buy ? Operation::Sell : Operation::Buy;
}

void safePrint(const string& text) {//безопасный вывод в консоль
    lock_guard<mutex> lock(coutMutex);
    cout << text << endl;
}

void handleSignal(int) {//обработка cntrl+c
    stopRequested = true;
}

int readPositiveInt(const string& prompt) {//получение ввода только положительного числа 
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
        safePrint("Enter a positive integer.");
    }
}

bool containsId(const vector<int>& ids, int id) {//поиск id в векторе
    return find(ids.begin(), ids.end(), id) != ids.end();
}

bool hasUnreservedClientLocked() {//поиск в очереди незарезервированного 
    return any_of(clientQueue.begin(), clientQueue.end(), [](const Client& client) {
        return !client.reserved;
    });
}

int findNextUnreservedClientLocked(size_t startIndex) {//поиск индекса первого незарезерв клиента
    for (size_t i = startIndex; i < clientQueue.size(); ++i) {
        if (!clientQueue[i].reserved) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

//поиск противоположной операции и нужной суммы у другого клиента
//рекурсия
bool findPartnersRecursiveLocked(size_t startIndex,Operation neededOperation,int remainingTokens,vector<int>& partnerIds) {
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

        //резерв клиента с добавлением его в нужных
        candidate.reserved = true;
        partnerIds.push_back(candidate.id);

        if (findPartnersRecursiveLocked(i + 1, neededOperation, remainingTokens - candidate.tokens, partnerIds)) {
            return true;
        }

        partnerIds.pop_back();
        candidate.reserved = false;
    }

    return false;
}

//проверка сбора нужной суммы 
bool canBuildSumLocked(size_t startIndex, Operation neededOperation, int remainingTokens, int skippedClientId) {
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

//проверка возможности обмена для всех нерезерв 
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

void cleanerThreadFunction() {//поток очистки
    safePrint("[Cleaner] started.");

    int removedNow = 0;

    {
        lock_guard<mutex> lock(queueMutex);

        const size_t oldSize = clientQueue.size();
        clientQueue.erase(remove_if(clientQueue.begin(), clientQueue.end(),
                                    [](const Client& client) {return !client.reserved;}),clientQueue.end());
        removedNow = static_cast<int>(oldSize - clientQueue.size());
        removedClients.fetch_add(removedNow);
    }

    queueCv.notify_all();

    cleanerRunning = false;
    queueCv.notify_all();

    safePrint("[Cleaner] stopped.");
}

void tryStartCleanerThread() {//запуск потока очистки, если остановился или уже запущен то не надо 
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

void generatorThreadFunction() {//поток генератор клиентов
    mt19937 generator(random_device{}());
    uniform_int_distribution<int> operationDist(0, 1);
    uniform_int_distribution<int> tokenDist(0, 2);
    uniform_int_distribution<int> delayDist(100, 350);

    const vector<int> tokenOptions = {2, 6, 12};

    while (!stopRequested) {
        this_thread::sleep_for(milliseconds(delayDist(generator)));

        unique_lock<mutex> lock(queueMutex);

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

        lock.unlock();
        queueCv.notify_all();
    }

    safePrint("[Generator] stopped.");
}

void cashierThreadFunction(int cashierNumber) {//поток кассы
    mt19937 generator(random_device{}() + cashierNumber);
    uniform_int_distribution<int> processingDist(150, 500);//случайное время обработки обмена

    while (!stopRequested) {//пока не остановили
        bool exchangeFound = false;
        bool failedBecauseNoPartners = false;
        bool shouldStartCleaner = false;
        bool shouldNotify = false;
        vector<int> partnerIds;

        const auto idleStart = steady_clock::now();//возможное время начала работы кассы

        {
            unique_lock<mutex> lock(queueMutex);//пока захвачен лругие не могут менять очередь

            queueCv.wait_for(lock, milliseconds(100), [] {//ложные пробуждения или стоп
                return stopRequested.load() || hasUnreservedClientLocked();
            });

            if (stopRequested) {
                break;
            }

            size_t searchStart = 0;

            while (true) {//поиск доступного клиента
                const int mainIndex = findNextUnreservedClientLocked(searchStart);
                if (mainIndex == -1) {
                    break;
                }

                Client& mainClient = clientQueue[mainIndex];
                mainClient.reserved = true;

                const int mainClientId = mainClient.id;//резерв чтобы другая касса не работала с ним
                partnerIds.clear();

                exchangeFound = findPartnersRecursiveLocked(0,
                                                            oppositeOperation(mainClient.operation),
                                                            mainClient.tokens,
                                                            partnerIds);

                if (exchangeFound) {//поиск клиента с противополодной операцией и суммой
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
            //обмен не нашли => очистка
            if (!exchangeFound && failedBecauseNoPartners && clientQueue.size() >= static_cast<size_t>(maxQueueSize) && !canAnyExchangeLocked()) {shouldStartCleaner = true;}}

        if (shouldNotify) {//если нашли обмен или не нашли и очередь полная, то нужно разбудить другие потоки
            queueCv.notify_all();
        }

        if (exchangeFound) {//обмен
            const int processingMs = processingDist(generator);

            const auto activeStart = steady_clock::now();
            this_thread::sleep_for(milliseconds(processingMs));
            const auto activeFinish = steady_clock::now();

            cashierActiveTimeMs[cashierNumber - 1] +=
                duration_cast<milliseconds>(activeFinish - activeStart).count();

            successfulExchanges.fetch_add(1);
        } else if (failedBecauseNoPartners) {//если не обмен то плюсуем простой 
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
        out << "[Cashier " << cashierNumber << "] stopped.";
        safePrint(out.str());
    }
}

void joinCleanerThreads() {//ожидание всех очисток
    lock_guard<mutex> lock(cleanerThreadsMutex);

    for (thread& cleanerThread : cleanerThreads) {
        if (cleanerThread.joinable()) {
            cleanerThread.join();
        }
    }
}

void printFinalStatistics() {//вывод финальной статистики
    ostringstream out;

    out << "\nfinal statistics\n";
    out << "Total free time of cashiers: "
        << totalIdleTimeMs.load() << " ms\n";

    for (int i = 0; i < cashierCount; ++i) {
        out << "active processing time of cashier " << (i + 1) << ": "
            << cashierActiveTimeMs[i] << " ms\n";
    }

    out << "successful exchanges: " << successfulExchanges.load() << "\n";
    out << "deleted clients during queue cleanup: " << removedClients.load() << "\n";

    safePrint(out.str());
}

int main() {
    signal(SIGINT, handleSignal);//при ctrl+c остановка

    maxQueueSize = readPositiveInt("insert max queue size: ");
    cashierCount = readPositiveInt("insert cashier count: ");
    cashierActiveTimeMs.assign(cashierCount, 0);

    safePrint("\nprogramm started. Press Ctrl+C to stop.\n");

    thread generatorThread(generatorThreadFunction);//создание потока генератора клиентов 

    vector<thread> cashierThreads;//кассы 
    for (int i = 1; i <= cashierCount; ++i) {
        cashierThreads.emplace_back(cashierThreadFunction, i);
    }

    while (!stopRequested) {//поток ждет сигнала стоп
        this_thread::sleep_for(milliseconds(100));
    }

    queueCv.notify_all();//все потоки реагируют на стоп 

    if (generatorThread.joinable()) {//проверка и ожидание генератора клиентов
        generatorThread.join();
    }

    for (thread& cashierThread : cashierThreads) {//проверка и ожидание касс
        if (cashierThread.joinable()) {
            cashierThread.join();
        }
    }

    joinCleanerThreads();
    printFinalStatistics();

    return 0;
}