// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "qt_wallet_controller.hpp"
#include <QMainWindow>
#include <functional>

class QLabel;
class QLineEdit;
class QPushButton;
class QPlainTextEdit;
class QTableWidget;
class QWidget;

namespace cupid::qt_wallet {
/** Native Widgets front end for the local controller. No secrets are retained
 * in the window's public state or passed through command-line arguments. */
class WalletWindow final : public QMainWindow {
public:
    explicit WalletWindow(ConsensusParams params = {}, QWidget* parent = nullptr);
private:
    void action(const std::function<void()>& perform);
    void update_controls();
    void clear_views();
    void refresh_views();
    void load_history(std::uint64_t first, std::uint64_t count, std::optional<Hash> tip);
    void show_history(const HistoryPage& page);
    void show_unavailable_history(const Hash& id);
    void show_utxos(const WatchUtxoPage& page);
    void show_pending(const PendingHistory& page);
    void prepare_payment();
    void prepare_rate_payment();
    void prepare_economical_payment();
    void prepare_replacement();
    void finish_payment(bool export_file);
    void restore_vault();
    void backup_vault();
    void rotate_passphrase();
    void open_watch_only();
    void preview_recovery();
    void scan_recovery();
    void select_issued_page();
    void recover_counters(bool resume);
    void prepare_offline();
    void status(const QString& message);
    QString owner_address(const Hash& owner) const;

    Controller controller_;
    std::optional<WatchUtxoCursor> utxo_cursor_;
    std::optional<WalletFeeCosts> utxo_costs_;
    std::uint64_t history_first_ = 1;
    std::optional<Hash> history_tip_;
    QLineEdit *node_path_{}, *vault_path_{}, *receive_address_{};
    QLineEdit *recipient_{}, *amount_{}, *fee_{}, *rate_{};
    QLabel *status_{}, *node_state_{}, *vault_state_{}, *balance_{}, *history_range_{}, *fee_state_{};
    QLabel* utxo_fee_state_{};
    QPushButton *node_browse_{}, *node_open_{}, *node_close_{}, *vault_browse_{}, *vault_open_{},
        *vault_create_{}, *vault_close_{}, *backup_{}, *restore_{}, *rotate_{}, *receive_{}, *refresh_{},
        *history_older_{}, *history_latest_{}, *utxo_next_{}, *utxo_first_{}, *utxo_assess_{}, *fee_observe_{}, *fee_estimate_{},
        *prepare_{}, *prepare_rate_{}, *prepare_economical_{}, *export_{}, *submit_{}, *discard_{}, *rpc_open_{}, *watch_open_{},
        *watch_close_{}, *recovery_preview_{}, *recovery_advance_{}, *check_submission_{},
        *resume_issuance_{},
        *offline_change_{}, *offline_sign_{}, *recovery_scan_{}, *issued_page_{}, *clear_page_{}, *replace_{};
    QString page_scope_;
    QPlainTextEdit* review_text_{};
    QTableWidget *history_{}, *pending_{}, *utxos_{};
};
} // namespace cupid::qt_wallet
