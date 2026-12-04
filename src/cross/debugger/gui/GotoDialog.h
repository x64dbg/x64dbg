#pragma once

#include <Bridge.h>
#include <QDialog>
#include <QString>

class HistoryLineEdit;
class QDialogButtonBox;
class QLabel;

class GotoDialog : public QDialog
{
    Q_OBJECT

public:
    explicit GotoDialog(QWidget* parent = nullptr);
    ~GotoDialog() override;

    void setInitialExpression(const QString & expression);
    void refresh();
    [[nodiscard]] duint address() const { return mAddress; }

protected:
    void showEvent(QShowEvent* event) override;
    void accept() override;

private slots:
    void onTextChanged(const QString & text);

private:
    static bool evaluate(const QString & text, duint & outAddr, bool & validExpr, bool & validPtr);

    HistoryLineEdit* mEdit = nullptr;
    QLabel* mStatusLabel = nullptr;
    QDialogButtonBox* mButtons = nullptr;
    duint mAddress = 0;
};
