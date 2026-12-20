#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"

namespace netdisk::controller::security
{
    auto UserAuthenticator::loginUser(const repository::User& user) -> std::string
    {
        Principal principal{
            .id_ = user.getId(), .username_ = user.getUsername(), .auth_ = user.getAuth()};
        if (principal.id_ == data::User::invalid_id_ || principal.username_.empty())
        {
            throw std::invalid_argument("Invalid login principal");
        }
        auto token = signer_.issue(principal.username_);
        MapType::accessor acc;
        map_.insert(acc, principal.username_);
        auto& entry = acc->second;
        if (entry.principal_.id_ != principal.id_ || entry.principal_.auth_ != principal.auth_)
        {
            entry.tokens_.clear();
        }
        entry.principal_ = std::move(principal);
        entry.tokens_.add(token);
        return token;
    }

    auto UserAuthenticator::authenticate(const std::string& token,
                                         std::optional<std::string_view> username)
        -> std::optional<Principal>
    {
        if (token.empty())
        {
            return {};
        }
        auto subject = signer_.verify(token);
        if (!subject || (username && *subject != *username))
        {
            return {};
        }
        MapType::accessor acc;
        if (!map_.find(acc, *subject) || !acc->second.tokens_.validateAndRefresh(token))
        {
            return {};
        }
        return acc->second.principal_;
    }

    auto UserAuthenticator::getTokens(const std::string& username) const
        -> std::optional<std::vector<std::string>>
    {
        MapType::const_accessor cacc;
        if (!map_.find(cacc, username))
        {
            return std::nullopt;
        }
        return cacc->second.tokens_.getAll();
    }

    auto UserAuthenticator::removeToken(const std::string& username, const std::string& token)
        -> bool
    {
        MapType::accessor acc;
        if (!map_.find(acc, username))
        {
            return false;
        }
        return acc->second.tokens_.remove(token);
    }

    void TokenList::removeNode(TokenNode* node)
    {
        index_.erase(node->token_);
        lru_list_.erase(lru_list_.iterator_to(*node));
        delete node;
    }

    void TokenList::promoteToFront(TokenNode* node)
    {
        lru_list_.splice(lru_list_.begin(), lru_list_, lru_list_.iterator_to(*node));
    }

    TokenList::~TokenList() { clear(); }

    void TokenList::add(std::string token)
    {
        if (auto iter = index_.find(token); iter != index_.end())
        {
            // 已存在 → LRU 刷新
            promoteToFront(iter->second);
            return;
        }

        // 新建节点
        auto* node = new TokenNode(std::move(token));
        lru_list_.push_front(*node);
        index_.try_emplace(node->token_, node);

        // 超限淘汰
        while (lru_list_.size() > MAX_TOKENS_)
        {
            TokenNode& oldest = lru_list_.back();
            removeNode(&oldest);
        }
    }

    auto TokenList::validateAndRefresh(const std::string& token) -> bool
    {
        auto iter = index_.find(token);
        if (iter == index_.end())
        {
            return false;
        }

        promoteToFront(iter->second);
        return true;
    }

    auto TokenList::getAll() const -> std::vector<std::string>
    {
        std::vector<std::string> result;
        result.reserve(lru_list_.size());
        for (const auto& node : lru_list_)
        {
            result.push_back(node.token_);
        }
        return result;
    }

    auto TokenList::remove(const std::string& token) -> bool
    {
        auto iter = index_.find(token);
        if (iter == index_.end())
        {
            return false;
        }
        removeNode(iter->second);
        return true;
    }

    auto TokenList::empty() const -> bool { return lru_list_.empty(); }

    void TokenList::clear()
    {
        index_.clear();
        lru_list_.clear_and_dispose([](TokenNode* p) { delete p; });
    }
} // namespace netdisk::controller::security
