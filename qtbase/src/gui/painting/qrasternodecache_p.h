#ifndef QRASTERNODECACHE_P_H
#define QRASTERNODECACHE_P_H

#include <QtCore/qhash.h>

QT_BEGIN_NAMESPACE

// Cost-bounded LRU for raster data. Store the value in the hash node so a
// cold glyph needs only one node allocation. Like QCache, this relies on
// Qt 5 QHash keeping node addresses stable across rehashes. Never share it.
template <typename Key, typename Value>
class QRasterNodeCache
{
    Q_DISABLE_COPY(QRasterNodeCache)
    struct Node {
        Value value{};
        Key key{};
        Node *prev = nullptr;
        Node *next = nullptr;
        int cost = 0;
    };
    QHash<Key, Node> nodes;
    Node *first = nullptr;
    Node *last = nullptr;
    int total = 0;
    const int limit;

    void unlink(Node *node)
    {
        if (node->prev)
            node->prev->next = node->next;
        else
            first = node->next;
        if (node->next)
            node->next->prev = node->prev;
        else
            last = node->prev;
    }

    void prepend(Node *node)
    {
        node->prev = nullptr;
        node->next = first;
        if (first)
            first->prev = node;
        else
            last = node;
        first = node;
    }

public:
    explicit QRasterNodeCache(int budget) : limit(budget) {}
    int size() const { return nodes.size(); }
    bool contains(const Key &key) const { return nodes.contains(key); }
    bool needsTrim(int cost) const { return total + cost > limit; }

    const Value *object(const Key &key)
    {
        auto it = nodes.find(key);
        if (it == nodes.end())
            return nullptr;
        auto *node = &it.value();
        if (first != node) {
            unlink(node);
            prepend(node);
        }
        return &node->value;
    }

    Value *allocate(const Key &key, int cost)
    {
        Q_ASSERT(cost > 0 && cost <= limit);
        auto *node = &nodes[key];
        if (node->cost) {
            unlink(node);
            total -= node->cost;
        } else {
            node->key = key;
        }
        node->cost = cost;
        total += cost;
        prepend(node);
        while (total > limit) {
            auto *victim = last;
            total -= victim->cost;
            unlink(victim);
            const Key victimKey = victim->key;
            nodes.remove(victimKey);
        }
        return &node->value;
    }
};

QT_END_NAMESPACE
#endif
