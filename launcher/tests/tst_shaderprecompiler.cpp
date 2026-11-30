#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "ShaderPrecompiler.h"

// A stand-in for uc2-run --precompile-shaders: records its arguments to
// $FAKE_ARGS_OUT, prints $FAKE_LINES (one per line) and exits $FAKE_EXIT.
static void writeScript(const QString &path) {
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$FAKE_ARGS_OUT\"\nprintf '%b' \"$FAKE_LINES\"\nexit ${FAKE_EXIT:-0}\n");
    f.close();
    f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

class TstShaderPrecompiler : public QObject {
    Q_OBJECT
    QTemporaryDir dir;
    QString runtime, data, args;

private slots:
    void initTestCase() {
        runtime = dir.filePath("uc2-run");
        data = dir.filePath("data dir");
        args = dir.filePath("args.txt");
        writeScript(runtime);
    }
    void init() {
        qputenv("UC2_RUN", runtime.toUtf8());
        qputenv("UC2_DATA_DIR", data.toUtf8());
        qputenv("FAKE_ARGS_OUT", args.toUtf8());
        qunsetenv("FAKE_EXIT");
        qunsetenv("FAKE_LINES");
    }

    void progressLinesMoveTheBar() {
        ShaderPrecompiler p;
        p.readLine("shaders 0/40");
        QCOMPARE(p.progress(), 0.0);
        p.readLine("shaders 10/40");
        QCOMPARE(p.progress(), 0.25);
        QVERIFY(p.status().contains("10 of 40"));
        p.readLine("something else");  // ignored
        QCOMPARE(p.progress(), 0.25);
    }

    void runsTheRuntimeAndReportsTheResult() {
        qputenv("FAKE_LINES", "shaders 0/2\\nshaders 2/2\\nshaders ready: 2 pipelines, 1 vertex and 2 pixel shaders in 0.1 s\\n");
        ShaderPrecompiler p;
        QSignalSpy fin(&p, &ShaderPrecompiler::finished);
        QVERIFY(p.start());
        QVERIFY(p.running());
        QVERIFY(!p.start());  // one at a time
        QVERIFY(fin.wait(10000));
        QCOMPARE(fin.first().at(0).toBool(), true);
        QVERIFY(!p.running());
        QCOMPARE(p.progress(), 1.0);
        QVERIFY2(p.status().contains("2 pipelines"), qPrintable(p.status()));
        QFile a(args);
        QVERIFY(a.open(QIODevice::ReadOnly));
        const QStringList got = QString::fromUtf8(a.readAll()).split('\n', Qt::SkipEmptyParts);
        QCOMPARE(got.value(0), QString("--precompile-shaders"));
        QCOMPARE(got.value(2), data);
        QVERIFY(QFileInfo(data + "/logs").isDir());
    }

    void nothingSavedYetSaysSo() {
        qputenv("FAKE_LINES", "shaders 0/0\\nshaders ready: 0 pipelines, 0 vertex and 0 pixel shaders in 0.0 s\\n");
        ShaderPrecompiler p;
        QSignalSpy fin(&p, &ShaderPrecompiler::finished);
        QVERIFY(p.start());
        QVERIFY(fin.wait(10000));
        QVERIFY(p.status().contains("Nothing to compile yet"));
    }

    void failureIsReported() {
        qputenv("FAKE_EXIT", "1");
        qputenv("FAKE_LINES", "shaders: no Vulkan device\\n");
        ShaderPrecompiler p;
        QSignalSpy fin(&p, &ShaderPrecompiler::finished);
        QVERIFY(p.start());
        QVERIFY(fin.wait(10000));
        QCOMPARE(fin.first().at(0).toBool(), false);
        QVERIFY(p.status().contains("no Vulkan device"));
    }

    void missingRuntimeIsReported() {
        qputenv("UC2_RUN", dir.filePath("nope").toUtf8());
        ShaderPrecompiler p;
        QVERIFY(!p.start());
        QVERIFY(p.status().contains("runtime"));
    }
};

QTEST_GUILESS_MAIN(TstShaderPrecompiler)
#include "tst_shaderprecompiler.moc"
