#pragma once

#include<iostream>
#include<vector>		// vector数组
#include<random>		// mt19937随机数生成器
#include<shared_mutex>	// 读写锁，C++17
#include<utility>		// pair
#include<memory>		// shared_ptr/make_shared
#include<fstream>		// 实现持久化落盘
#include<mutex>			// unique_lock
#include<string>		// string

// 跳表节点结构
template<typename K, typename V>
struct SkipListNode {
	K key;
	V value;

	// vector<pair<next, span>>
	// 每层对应的后继节点，levels[i]代表第i层的下一个节点
	// 每层，从此节点到下个节点的跨度
	std::vector<std::pair<std::shared_ptr<SkipListNode<K, V>>, int>> levels;

	// 初始化时，将next数组初始化为 level + 1 个空指针
	SkipListNode(const K& k, const V& v, int level)
		: key(k), value(v), levels(level + 1, { nullptr, 0 }) {
	}
};

// 跳表本体结构
template<typename K, typename V>
class SkipList {
private:
	mutable	std::shared_mutex mtx;	// 读写锁（读共享，写互斥），mutable修饰使其在const修饰的函数中也能修改

	int max_level;	// 跳表允许的最大层数
	int cur_level;	// 跳表当前实际用到的最大层数
	size_t size;	// 跳表当前数据个数
	std::mt19937 rng; // 随机数生成器
	std::uniform_int_distribution<int> dis;	// 分布器
	std::shared_ptr<SkipListNode<K, V>> dummy_head;	// 哨兵头节点
	std::vector<std::pair<int, SkipListNode<K, V>*>> prevArrs;	// 前驱数组，存放rank及next信息

	// 随机生成新节点层数
	int random_level() {
		int level = 0;
		while (level < max_level && dis(rng) == 1) {
			level++;
		}
		return level;
	}

	// find+rank
	// 适用于find、range_query、rank、find_with_rank
	std::pair<int, std::shared_ptr<SkipListNode<K, V>>> find_by_key(const K& key) const {
		auto cur = dummy_head;
		int rank = 0;
		for (int i = cur_level; i >= 0; i--) {
			while (cur->levels[i].first && cur->levels[i].first->key < key) {
				rank += cur->levels[i].second;
				cur = cur->levels[i].first;
			}
		}

		return { rank + 1, cur->levels[0].first };
	}

	// find并且处理prevArrs，存放pair<rank, ptr>
	// 适用于insert、erase
	std::shared_ptr<SkipListNode<K, V>> find_prev(const K& key) {
		int rank = 0;
		auto cur = dummy_head;
		for (int i = cur_level; i >= 0; i--) {
			while (cur->levels[i].first && cur->levels[i].first->key < key) {
				rank += cur->levels[i].second;
				cur = cur->levels[i].first;
			}

			// cur.get()，借用cur的地址，shared_ptr计数并不会+1
			prevArrs[i] = { rank, cur.get() };
		}

		return cur->levels[0].first;
	}

	// insert核心代码，放private并且不加锁，以便load使用
	void insert_internal(const K& key, const V& value) {
		auto cur = find_prev(key);

		// 检查key是否已存在，存在则更新值
		if (cur && cur->key == key) {
			cur->value = value;
			return;
		}

		// key如果不存在，则插入
		// 如果新节点层数 > 当前最高层，则把高出来的那几层前驱改成头节点
		// 创建节点与随机生成新节点层数
		int new_level = random_level();
		auto new_node = std::make_shared<SkipListNode<K, V>>(key, value, new_level);
		int new_rank = prevArrs[0].first + 1;

		if (new_level > cur_level) {
			for (int i = cur_level + 1; i <= new_level; i++) {
				// prevArrs的rank可能会存在之前插入的旧值，所以需要置0，否则prevArrs[i].second->levels[i].second = new_rank - prevArrs[i].first，可能会出问题
				prevArrs[i] = { 0, dummy_head.get() };
			}
			// 更新当前最大level
			cur_level = new_level;
		}

		// 先从 new_level 及以下，共同维护next与span
		for (int i = 0; i <= new_level; i++) {
			// 维护next
			new_node->levels[i].first = prevArrs[i].second->levels[i].first;
			prevArrs[i].second->levels[i].first = new_node;

			// 维护span
			int old_span = prevArrs[i].second->levels[i].second;
			prevArrs[i].second->levels[i].second = new_rank - prevArrs[i].first;
			if (old_span == 0) {
				// 如果是在末尾插入，则span为0
				new_node->levels[i].second = 0;
			}
			else {
				new_node->levels[i].second = old_span - prevArrs[i].second->levels[i].second + 1;
			}
		}

		// 再从 new_level+1 ~ cur_level，单独维护前驱节点的span
		for (int i = new_level + 1; i <= cur_level; i++) {
			int old_span = prevArrs[i].second->levels[i].second;
			if (old_span != 0) {
				prevArrs[i].second->levels[i].second++;
			}
		}

		// 更新size
		size++;
	}

	// clear核心代码，放private并且不加锁，以便load使用
	void clear_internal() {
		auto cur = dummy_head->levels[0].first;

		for (int i = 0; i <= cur_level; i++) {
			dummy_head->levels[i].first = nullptr;
			dummy_head->levels[i].second = 0;
		}

		while (cur) {
			auto next = cur->levels[0].first;
			cur->levels.clear();
			cur = next;
		}

		// 清空prevArrs
		for (auto& p : prevArrs) {
			p = { 0, nullptr };
		}

		cur_level = 0;
		size = 0;
	}

public:
	// 显式构造函数
	explicit SkipList(int max_level_)
		:max_level(max_level_), cur_level(0), size(0), rng(std::random_device{}()), dis(0, 1) {
		// std::random_device{}()，std::random_device{}是先创建匿名临时对象，随后的()是调用重载运算符，返回一个真随机数当种子，去初始化std::mt19937随机数生成器

		// 判断输入数据合法性
		if (max_level < 0) {
			throw std::invalid_argument("[SkipList] invalid argument, max_level < 0");
		}

		// K(), V()这里指的是K和V调用其默认构造
		dummy_head = std::make_shared<SkipListNode<K, V>>(K(), V(), max_level);

		// 构建前驱数组
		prevArrs = std::vector<std::pair<int, SkipListNode<K, V>*>>(max_level + 1, { 0, nullptr });
	}

	// 1.1 查询节点与排名
	std::pair<bool, int> find_with_rank(const K& key, V& out_value) const {
		// 共享读锁
		std::shared_lock<std::shared_mutex> lock(mtx);

		auto cur = find_by_key(key);

		if (cur.second && cur.second->key == key) {
			out_value = cur.second->value;
			return { true, cur.first };
		}
		return { false, 0 };
	}

	// 1.2 单独查询节点
	bool find(const K& key, V& out_value) const {
		return find_with_rank(key, out_value).first;
	}

	// 1.3 单独获取排名
	int rank(const K& key) const {
		std::shared_lock<std::shared_mutex> lock(mtx);
		auto cur = find_by_key(key);
		if (cur.second && cur.second->key == key) {
			return cur.first;
		}
		return -1;
	}

	// 1.4 范围查询
	std::vector<std::pair<K, V>> range_query(const K& start, const K& end) const {
		if (start > end) {
			return {};
		}

		std::shared_lock<std::shared_mutex> lock(mtx);

		auto cur = find_by_key(start).second;

		std::vector<std::pair<K, V>> ret;
		while (cur && cur->key <= end) {
			ret.emplace_back(cur->key, cur->value);
			cur = cur->levels[0].first;
		}
		return ret;
	}

	// 1.5 根据排名获取键值对
	std::pair<bool, std::pair<K, V>> find_by_rank(int rank) const {
		std::shared_lock<std::shared_mutex> lock(mtx);

		if (rank <= 0 || rank > size) {
			return { false, {} };
		}

		auto cur = dummy_head;
		int cur_rank = 0;
		for (int i = cur_level; i >= 0; i--) {
			while (cur->levels[i].first && cur->levels[i].second + cur_rank < rank) {
				cur_rank += cur->levels[i].second;
				cur = cur->levels[i].first;
			}
		}
		cur = cur->levels[0].first;
		cur_rank++;

		if (cur_rank == rank && cur != nullptr) {
			return { true, {cur->key, cur->value} };
		}
		return { false, {} };
	}

	// 2.1 插入节点
	void insert(const K& key, const V& value) {
		// 独占写锁
		std::unique_lock<std::shared_mutex> lock(mtx);
		insert_internal(key, value);
	}

	// 2.2 删除节点
	bool erase(const K& key) {
		std::unique_lock<std::shared_mutex> lock(mtx);

		// 1、找每层前驱
		auto cur = find_prev(key);

		// 节点如果不存在，返回false
		if (!cur || cur->key != key) {
			return false;
		}
		// 2、逐层删节点
		// 先从 erase_level 及以下，共同维护next与span
		int erase_level = static_cast<int>(cur->levels.size()) - 1;
		for (int i = 0; i <= erase_level; i++) {
			// 维护next
			prevArrs[i].second->levels[i].first = cur->levels[i].first;

			// 维护span
			if (cur->levels[i].second == 0) {
				prevArrs[i].second->levels[i].second = 0;
			}
			else {
				prevArrs[i].second->levels[i].second += cur->levels[i].second - 1;
			}
		}

		// 再从 erase_level+1 ~ cur_level，单独维护前驱节点的span
		for (int i = erase_level + 1; i <= cur_level; i++) {
			int old_span = prevArrs[i].second->levels[i].second;
			if (old_span != 0) {
				prevArrs[i].second->levels[i].second--;
			}
		}

		// 3、更新当前最高层
		while (cur_level > 0 && !dummy_head->levels[cur_level].first) {
			cur_level--;
		}

		// 4、更新size
		size--;

		return true;
	}

	// 2.3 清空跳表
	void clear() {
		std::unique_lock<std::shared_mutex> lock(mtx);
		clear_internal();
	}

	// 3.1 打印所有元素
	void print_all() const {
		std::shared_lock<std::shared_mutex> lock(mtx);

		auto cur = dummy_head->levels[0].first;

		while (cur) {
			std::cout << '[' << cur->key << ": " << cur->value << "] ";
			cur = cur->levels[0].first;
		}
	}

	// 3.2 获取当前元素个数
	size_t get_size() const {
		std::shared_lock<std::shared_mutex> lock(mtx);

		return size;
	}

	// 4.1 全量快照写入磁盘文件
	bool dump(const std::string& filename) const {
		std::ofstream ofs(filename);
		if (!ofs.is_open()) {
			return false;
		}

		std::vector<std::pair<K, V>> tmp;
		{
			// 持有读锁并把KV表复制到其他内存中，再从其他内存写入磁盘，避免耗时较长的io操作全程持有锁
			std::shared_lock<std::shared_mutex> lock(mtx);

			tmp.resize(size);
			int idx = 0;

			auto cur = dummy_head->levels[0].first;
			while (cur) {
				tmp[idx++] = { cur->key, cur->value };
				cur = cur->levels[0].first;
			}
		}

		int n = static_cast<int>(tmp.size());
		for (int i = 0; i < n; i++) {
			ofs << tmp[i].first << " " << tmp[i].second << "\n";
		}

		ofs.close();
		return true;
	}

	// 4.2 从磁盘中加载文件
	bool load(const std::string& filename) {
		std::ifstream ifs(filename);
		if (!ifs.is_open()) {
			return false;
		}

		K key;
		V val;
		std::vector<std::pair<K, V>> tmp;
		while (ifs >> key >> val) {
			tmp.emplace_back(key, val);
		}
		ifs.close();

		std::unique_lock<std::shared_mutex> lock(mtx);

		// 先清空原有数据
		clear_internal();

		int n = static_cast<int>(tmp.size());
		for (int i = 0; i < n; i++) {
			insert_internal(tmp[i].first, tmp[i].second);
		}

		return true;
	}

	// 析构函数
	~SkipList() {
		// 先调用clear_internal，防止数据量过大，析构函数递归调用导致的栈溢出问题
		clear_internal();
	}
};
