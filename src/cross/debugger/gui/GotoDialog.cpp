#include "gui/GotoDialog.h"

#include <BasicView/HistoryLineEdit.h>
#include <Configuration.h>
#include <MiscUtil.h>
#include <QDialogButtonBox>
#include <QLabel>
#include <QPushButton>
#include <QShowEvent>
#include <QVBoxLayout>
#include <StringUtil.h>

GotoDialog::GotoDialog(QWidget* parent)
    : QDialog(parent)
{
    setModal(true);
    setWindowTitle(tr("Go to Expression"));
    setWindowIcon(DIcon("geolocation-goto"));
    setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
    setMinimumWidth(420);

    auto* layout = new QVBoxLayout(this);

    mEdit = new HistoryLineEdit(this);
    mEdit->setFont(ConfigFont("AbstractTableView"));
    mEdit->setPlaceholderText(tr("Symbol, register, or hex expression (e.g. main, libc:printf, rip, rsp+8, 0x401000)"));
    mEdit->loadSettings(QStringLiteral("GotoHistory"));
    layout->addWidget(mEdit);

    mStatusLabel = new QLabel(this);
    mStatusLabel->setTextFormat(Qt::RichText);
    mStatusLabel->setWordWrap(true);
    layout->addWidget(mStatusLabel);

    mButtons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(mButtons, &QDialogButtonBox::accepted, this, &GotoDialog::accept);
    connect(mButtons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(mButtons);

    connect(mEdit, &QLineEdit::textChanged, this, &GotoDialog::onTextChanged);

    onTextChanged(QString());
}

GotoDialog::~GotoDialog()
{
    mEdit->saveSettings(QStringLiteral("GotoHistory"));
}

void GotoDialog::setInitialExpression(const QString & expression)
{
    mEdit->setText(expression);
}

void GotoDialog::refresh()
{
    onTextChanged(mEdit->text());
}

void GotoDialog::showEvent(QShowEvent* event)
{
    QDialog::showEvent(event);
    onTextChanged(mEdit->text());
    mEdit->selectAll();
    mEdit->setFocus();
}

void GotoDialog::accept()
{
    duint value = 0;
    bool validExpr = false;
    bool validPtr = false;
    if(!evaluate(mEdit->text(), value, validExpr, validPtr) || !validPtr)
    {
        onTextChanged(mEdit->text());
        return;
    }

    mAddress = value;
    const QString trimmed = mEdit->text().trimmed();
    if(!trimmed.isEmpty())
        mEdit->addLineToHistory(trimmed);
    QDialog::accept();
}

bool GotoDialog::evaluate(const QString & text, duint & outAddr, bool & validExpr, bool & validPtr)
{
    outAddr = 0;
    validExpr = false;
    validPtr = false;

    if(!DbgIsDebugging())
        return false;

    const QByteArray utf8 = text.trimmed().toUtf8();
    if(utf8.isEmpty())
        return false;

    duint value = 0;
    if(!DbgFunctions()->ValFromString(utf8.constData(), &value))
        return false;

    validExpr = true;
    outAddr = value;

    unsigned char probe = 0;
    validPtr = DbgMemIsValidReadPtr(value) && DbgMemRead(value, &probe, sizeof(probe));
    return true;
}

void GotoDialog::onTextChanged(const QString & text)
{
    QPushButton* okButton = mButtons->button(QDialogButtonBox::Ok);
    const QString trimmed = text.trimmed();
    mStatusLabel->setToolTip(QString());

    if(!DbgIsDebugging())
    {
        mStatusLabel->setText(tr("<font color='#FF5555'><b>Not debugging...</b></font>"));
        okButton->setEnabled(false);
        return;
    }

    if(trimmed.isEmpty())
    {
        mStatusLabel->setText(tr("Enter a symbol, register, or hex expression (e.g. <code>main</code>, <code>libc:printf</code>, <code>rip</code>, <code>rsp+8</code>)."));
        okButton->setEnabled(false);
        return;
    }

    duint value = 0;
    bool validExpr = false;
    bool validPtr = false;
    evaluate(trimmed, value, validExpr, validPtr);

    if(!validExpr)
    {
        mStatusLabel->setText(tr("<font color='#FF5555'><b>Invalid expression...</b></font>"));
        okButton->setEnabled(false);
        return;
    }

    const QString addrStr = ToPtrString(value);
    if(!validPtr)
    {
        mStatusLabel->setText(tr("<font color='#FF5555'><b>Invalid memory address: </b></font>%1").arg(addrStr));
        okButton->setEnabled(false);
        return;
    }

    QString detail = addrStr;
    DbgSymbolInfo sym;
    if(DbgGetSymbolAt(value, sym))
    {
        QString label = sym.offset == 0
                        ? sym.name
                        : QStringLiteral("%1+0x%2").arg(sym.name, ToHexString(sym.offset));
        if(!sym.isPltStub && !sym.moduleName.isEmpty())
            label = QStringLiteral("%1.%2").arg(sym.moduleName, label);
        constexpr int kMaxStatusLabelChars = 96;
        if(label.size() > kMaxStatusLabelChars)
        {
            mStatusLabel->setToolTip(QStringLiteral("<p>%1</p>").arg(label.toHtmlEscaped()));
            label = label.left(kMaxStatusLabelChars - 3) + QStringLiteral("...");
        }
        detail += QStringLiteral(" (%1)").arg(label.toHtmlEscaped());
    }
    else
    {
        char modName[MAX_MODULE_SIZE] = "";
        if(DbgFunctions()->ModNameFromAddr(value, modName, true) && modName[0] != '\0')
            detail += QStringLiteral(" (%1)").arg(QString::fromUtf8(modName).toHtmlEscaped());
    }

    mStatusLabel->setText(tr("<font color='#00DD00'><b>Correct expression! -&gt; </b></font>%1").arg(detail));
    mAddress = value;
    okButton->setEnabled(true);
}
