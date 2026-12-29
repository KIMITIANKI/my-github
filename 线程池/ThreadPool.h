#pragma once

#include<iostream>				// cerr标准错误流
#include<chrono>				// milliseconds
#include<queue>					// queue
#include<thread>				// thread
#include<functional>			// function + bind
#include<mutex>					// mutex + unique_lock
#include<future>				// packaged_task + future
#include<memory>				// shared_ptr
#include<atomic>				// atomic
#include<stdexcept>				// runtime_error，这个库同时内置包含了<exception>
#include<vector>				// vector
#include<condition_variable>	// condition_variable

class ThreadPool {
private:
	// =========== 私有成员变量 ==========
	size_t core_pool_size;											// 核心线程数量
	size_t max_pool_size;											// 最大线程数量
	size_t tasks_capacity;											// 最大任务队列容量
	std::chrono::milliseconds keep_alive_time;						// 非核心线程超时回收等待时间

	std::atomic<size_t> alive_core_size{ 0 };						// 存活的核心线程数量
	std::atomic<size_t> alive_extra_size{ 0 };						// 存活的额外线程数量

	mutable std::mutex mtx;											// 互斥锁（const 成员函数需加锁，故声明为 mutable）
	std::condition_variable cv;										// 条件变量

	std::queue<std::function<void()>> tasks;						// 任务队列

	enum class PoolState { RUNNING, STOP, SHUTDOWN };
	PoolState state;												// 线程池状态

	enum class DispatchStatus { NEW_WORKER, ENQUEUE, FAILED_FULL };	// 核心调度函数返回值

	// 工作线程结构，线程+unique_ptr包裹的原子bool
	struct worker {
		std::thread th;
		std::unique_ptr<std::atomic<bool>> alive;

		template<typename F>
		explicit worker(F&& f)
			:alive(new std::atomic<bool>(true)) {
			auto tag = alive.get();

			th = std::thread([f, tag]() mutable {
				f();
				tag->store(false);
				});
		}

		// 显式声明移动构造与移动赋值
		worker(worker&&) = default;
		worker& operator=(worker&&) = default;
	};

	std::vector<worker> workers;									// 线程数组


	// ========== 私有成员函数 ==========
	// 线程工作循环
	void worker_loop(bool is_core) {
		while (true) {
			// 先创建task变量，进入临界区获取任务，出临界区执行任务
			std::function<void()> task;

			{
				// ========== 临界区 ==========
				std::unique_lock<std::mutex> lock(mtx);

				// 专门给extra_worker使用，判断是否超时等待
				bool woken = true;

				// 阻塞等待任务和线程池当前运行状态
				if (is_core) {
					cv.wait(lock, [this]() {
						return state != PoolState::RUNNING || !tasks.empty();
						});
				}
				else {
					woken = cv.wait_for(lock, keep_alive_time, [this]() {
						return state != PoolState::RUNNING || !tasks.empty();
						});
				}

				// 优先级1：STOP，直接退出
				if (state == PoolState::STOP) {
					return;
				}

				// 优先级2：SHUTDOWN，且任务队列为空
				if (state == PoolState::SHUTDOWN && tasks.empty()) {
					return;
				}

				// 走到这里，core 有两种可能
				//	1、SHUTDOWN 且任务队列非空，继续取并执行任务
				//	2、RUNNING 且任务队列非空，正常执行
				// 而 非core，还有额外一种可能
				//	3、RUNNING 但任务队列为空，说明超时了，所以接下来判断既可以用!woken也可以用tasks.empty()

				// 优先级3：非核心线程超时，且任务队列为空（超时时还会最后判断一次谓词，如果不满足wait_for才会返回false）
				if (!is_core && !woken) {
					return;
				}

				// 移动赋值获取任务
				task = std::move(tasks.front());
				tasks.pop();
				// ========== 临界区结束 ==========
			}
			// 执行任务
			task();
		}
	}

	// 回收workers里已返回的线程
	void reclaim_dead_workers() {
		int n = static_cast<int>(workers.size());
		int idx = 0;
		for (int i = 0; i < n; i++) {
			// 如果线程确认alive为false，就进行join操作，同时不需要给idx++
			if (!workers[i].alive->load()) {
				if (workers[i].th.joinable()) {
					workers[i].th.join();
				}
				continue;
			}

			// 如果线程仍然alive，就通过 idx!=i 判断之前是否有已经死亡的线程，如果有就把当前alive的线程句柄move到workers里死亡线程的那个位置
			if (idx != i) {
				workers[idx] = std::move(workers[i]);
			}

			// 只要线程alive，就让 idx++
			idx++;
		}

		if (idx != n) {
			workers.erase(workers.begin() + idx, workers.end());
		}
	}

	// 修改原子线程数
	void add_alive_count(bool is_core) {
		if (is_core) alive_core_size.fetch_add(1);
		else alive_extra_size.fetch_add(1);
	}
	void sub_alive_count(bool is_core) {
		if (is_core) alive_core_size.fetch_sub(1);
		else alive_extra_size.fetch_sub(1);
	}

	// 创建线程
	void create_worker(std::function<void()> first_task, bool is_core) {
		// 先回收可能存在的已返回线程
		reclaim_dead_workers();

		// 执行创建线程逻辑
		// 先让线程数+1
		add_alive_count(is_core);

		// 创建线程时的兜底，如果出异常了catch并回滚计数，异常继续抛出
		try {
			workers.emplace_back([this, first_task, is_core]() mutable {
				// C++14 lambda才有了广义捕获（移动捕获，初始化捕获）,这里为了兼容C++11，不用移动捕获first_task

				// 线程循环运行时的兜底，如果出问题了需要知道具体原因，并且确保即使出异常计数也能被正常回滚
				try {
					// 第一个task是submit或execute传给我们的，前者通过packaged_task内部实现异常捕获，后者lambda里自实现了异常捕获
					// 在这里被放到try的范围，属于零开销的防御式编程
					first_task();
					first_task = nullptr;

					worker_loop(is_core);
				}
				catch (const std::runtime_error& e) {
					std::cerr << "[Thread Pool] worker runtime_error: " << e.what() << "\n";
				}
				catch (const std::exception& e) {
					std::cerr << "[Thread Pool] worker exception: " << e.what() << "\n";
				}
				catch (...) {
					std::cerr << "[Thread Pool] unknown error\n";
				}

				// 无论是否异常最终都会执行线程数-1操作
				sub_alive_count(is_core);
				});
		}
		catch (...) {
			// 线程创建失败，回滚计数
			sub_alive_count(is_core);
			// 继续往submit/execute调用方递异常
			throw;
		}
	}

	// 核心调度函数-自动加锁，决定任务该以什么方式提交给线程池，返回调度结果
	DispatchStatus dispatch_task(std::function<void()> func) {
		// 加锁
		std::unique_lock<std::mutex> lock(mtx);

		// 1、先进行状态校验
		if (state != PoolState::RUNNING) {
			throw std::runtime_error("[Thread Pool] task runtime_error: Thread Pool is not running, can not submit task");
		}

		// 死亡线程只在创建新线程/析构时回收：死句柄短期驻留不影响调度，避免每次 dispatch 全量遍历

		// 2、核心线程阶段
		if (alive_core_size < core_pool_size) {
			create_worker(std::move(func), true);
			return DispatchStatus::NEW_WORKER;
		}

		// 3、队列缓冲阶段
		if (tasks.size() < tasks_capacity) {
			tasks.emplace(std::move(func));

			lock.unlock();
			cv.notify_one();
			return DispatchStatus::ENQUEUE;
		}

		// 4、非核心线程阶段
		if (alive_core_size + alive_extra_size < max_pool_size) {
			create_worker(std::move(func), false);
			return DispatchStatus::NEW_WORKER;
		}

		// 暂时无法提交，返回FAILED_FULL
		return DispatchStatus::FAILED_FULL;
	}


public:
	// 显式构造函数
	explicit ThreadPool(size_t core_pool_size_ = 4,
		size_t max_pool_size_ = 8,
		size_t tasks_capacity_ = 80,
		std::chrono::milliseconds keep_alive_time_ = std::chrono::milliseconds(3000))
		: core_pool_size(core_pool_size_), max_pool_size(max_pool_size_), tasks_capacity(tasks_capacity_), keep_alive_time(keep_alive_time_), state(PoolState::RUNNING) {
		// 初始化完毕，开始校验传参是否合格
		if (core_pool_size == 0) {
			throw std::invalid_argument("[Thread Pool] init error: core_pool_size must be greater than 0");
		}

		if (core_pool_size > max_pool_size) {
			throw std::invalid_argument("[Thread Pool] init error: core_pool_size cannot exceed max_pool_size");
		}

		if (tasks_capacity == 0) {
			throw std::invalid_argument("[Thread Pool] init error: tasks_capacity must be greater than 0");
		}

		// milliseconds::zero() 等价于 milliseconds(0)
		if (keep_alive_time <= std::chrono::milliseconds::zero()) {
			throw std::invalid_argument("[Thread Pool] init error: keep_alive_time must be greater than 0");
		}
	}


	// 提交函数
	template<typename F, typename... Args>
	auto submit(F&& f, Args&&... args) -> std::future<decltype(f(args...))> {
		using return_type = decltype(f(args...));

		auto task_ptr = std::make_shared<std::packaged_task<return_type()>>(
			std::bind(std::forward<F>(f), std::forward<Args>(args)...)
		);

		std::future<return_type> result_future = task_ptr->get_future();

		// 提交任务
		// 将任务包装成function<void()>，擦除类型，并且提交
		if (dispatch_task([task_ptr]() { (*task_ptr)(); }) == DispatchStatus::FAILED_FULL) {
			throw std::overflow_error("[Thread Pool] overflow_error: Thread Pool is full, task rejected");
		}
		return result_future;
	}


	// 无返回值任务提交函数
	template<typename F, typename... Args>
	void execute(F&& f, Args&&... args) {
		auto bound_task = std::bind(std::forward<F>(f), std::forward<Args>(args)...);
		auto func = [bound_task]() mutable {
			try {
				bound_task();
			}
			catch (const std::runtime_error& e) {
				// 优先捕获运行时异常，what信息更详细
				std::cerr << "[Thread Pool] task runtime_error: " << e.what() << "\n";
			}
			catch (const std::exception& e) {
				// 其他标准异常
				std::cerr << "[Thread Pool] task exception: " << e.what() << "\n";
			}
			catch (...) {
				// 兜底，未知异常
				std::cerr << "[Thread Pool] task unknown error\n";
			}
			};

		// 提交任务
		// 将任务包装成function<void()>，擦除类型，并且提交
		if (dispatch_task(std::move(func)) == DispatchStatus::FAILED_FULL) {
			throw std::overflow_error("[Thread Pool] overflow_error: Thread Pool is full, task rejected");
		}
	}


	// 获取当前活跃线程数
	size_t get_alive_count() const {
		// 两次 load 不是同一个原子快照，所以返回值可能有偏差，仅供参考，内部业务逻辑不依赖该函数
		return alive_core_size.load() + alive_extra_size.load();
	}


	// 获取当前排队任务数
	size_t get_queue_size() const {
		std::unique_lock<std::mutex> lock(mtx);
		return tasks.size();
	}


	// 获取线程池当前状态
	bool is_running() const {
		std::unique_lock<std::mutex> lock(mtx);
		return state == PoolState::RUNNING;
	}


	// shutdown，软关闭，等待任务队列完成
	void shutdown() {
		{
			std::unique_lock<std::mutex> lock(mtx);
			// 保证state状态只修改一次
			if (state != PoolState::RUNNING) {
				return;
			}
			state = PoolState::SHUTDOWN;
		}
		cv.notify_all();
	}


	// shutdown_now，硬关闭，立刻停止取任务
	void shutdown_now() {
		std::queue<std::function<void()>> discarded_tasks;
		{
			std::unique_lock<std::mutex> lock(mtx);

			// 如果处于STOP状态则返回，否则即使是SHUTDOWN，也升级为STOP
			if (state == PoolState::STOP) {
				return;
			}
			state = PoolState::STOP;

			// 移动赋值（不在临界区创建discardede_tasks并且出临界区销毁，这会延长我们持有锁的时间）
			discarded_tasks = std::move(tasks);
		}
		cv.notify_all();

		// 出了函数，discarded_tasks自动销毁
	}


	// 析构函数
	~ThreadPool() {
		// 析构时默认shutdown软关闭
		shutdown();

		// 统一等待所有线程彻底退出
		for (auto& w : workers) {
			if (w.th.joinable()) {
				w.th.join();
			}
		}
	}


	// 显式禁用拷贝
	ThreadPool(const ThreadPool&) = delete;
	ThreadPool& operator=(const ThreadPool&) = delete;
};
