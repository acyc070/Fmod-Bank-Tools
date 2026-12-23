#include "rebuild_worker.h"
#include "fileio.h"
#include <fsbank_errors.h>
#include "global_errors.h"

namespace {

quint32 getWavDurationMs(const QString &wavPath)
{
    QFile f(wavPath);
    if (!f.open(QIODevice::ReadOnly)) return 0;

    QDataStream in(&f);
    in.setByteOrder(QDataStream::LittleEndian);

    char id[4];
    quint32 size = 0;
    if (in.readRawData(id, 4) != 4 || std::strncmp(id, "RIFF", 4) != 0) return 0;
    in >> size;
    if (in.readRawData(id, 4) != 4 || std::strncmp(id, "WAVE", 4) != 0) return 0;

    quint32 byteRate = 0;
    quint32 dataSize = 0;

    while (!in.atEnd()) {
        if (in.readRawData(id, 4) != 4) break;
        in >> size;

        if (std::strncmp(id, "fmt ", 4) == 0 && size >= 16) {
            quint16 audioFormat = 0, numChannels = 0;
            quint32 sampleRate = 0;
            in >> audioFormat >> numChannels >> sampleRate >> byteRate;
            if (size > 12) {
                f.seek(f.pos() + (size - 12));
            }
        } else if (std::strncmp(id, "data", 4) == 0) {
            dataSize = size;
            break;
        } else {
            f.seek(f.pos() + size);
        }

        // RIFF chunks are 2-byte aligned
        if (size % 2 != 0 && !in.atEnd()) {
            f.seek(f.pos() + 1);
        }
    }

    if (byteRate == 0) return 0;
    return static_cast<quint32>((static_cast<quint64>(dataSize) * 1000ULL) / byteRate);
}

void patchEventDurations(QByteArray &bankHeader, quint32 oldMs, quint32 newMs)
{
    // Guard against short/round numbers (< 250ms) to avoid false-positive metadata collisions
    if (oldMs < 250 || newMs <= oldMs) return;

    // 1. Patch 32-bit unsigned integer millisecond values (FMOD Studio TIML / SNDI chunks)
    QByteArray oldIntBytes(reinterpret_cast<const char*>(&oldMs), 4);
    QByteArray newIntBytes(reinterpret_cast<const char*>(&newMs), 4);

    int pos = 0x28;
    while ((pos = bankHeader.indexOf(oldIntBytes, pos)) != -1) {
        bankHeader.replace(pos, 4, newIntBytes);
        pos += 4;
    }

    // 2. Patch 32-bit float second values (used in some FMOD Studio versions)
    float oldSec = static_cast<float>(oldMs) / 1000.0f;
    float newSec = static_cast<float>(newMs) / 1000.0f;
    QByteArray oldFloatBytes(reinterpret_cast<const char*>(&oldSec), 4);
    QByteArray newFloatBytes(reinterpret_cast<const char*>(&newSec), 4);

    pos = 0x28;
    while ((pos = bankHeader.indexOf(oldFloatBytes, pos)) != -1) {
        bankHeader.replace(pos, 4, newFloatBytes);
        pos += 4;
    }
}

} // namespace

RebuildWorker::RebuildWorker(QObject *parent) : QObject(parent) {}

void RebuildWorker::rebuild_bank()
{
    // ==========================================
    // INITIALISATION & CONFIGURATION LOADING
    // ==========================================
    ErrorChecks errorChecks = ErrorChecks::Success;

    QString config = QString("%1/config.ini").arg(QCoreApplication::applicationDirPath());
    QSettings settings(config, QSettings::IniFormat);

    settings.beginGroup("Directorys");
    QString fsbDir = QString("%1/fsb/").arg(QCoreApplication::applicationDirPath());
    QString bankDir = QString("%1/").arg(fileio::resolveFolderPath(settings.value("BankDir").toString()));
    QString wavDir = QString("%1/").arg(fileio::resolveFolderPath(settings.value("WavDir").toString()));
    QString rebuildDir = QString("%1/").arg(fileio::resolveFolderPath(settings.value("RebuildDir").toString()));
    QString cacheDir = QString("%1/").arg(fileio::resolveFolderPath(settings.value("CacheDir").toString()));
    settings.endGroup();

    settings.beginGroup("Options");
    QString format = settings.value("Format").toString();
    unsigned int quality = settings.value("Quality").toUInt();
    unsigned int cpuThreads = settings.value("CPUThreads").toUInt();
    QString defaultSettings = settings.value("DefaultSettings").toString();
    QString encodeSyncPoint = settings.value("EncodeSyncPoint").toString();
    QString looping = settings.value("Looping").toString();
    QString embededFileNames = settings.value("EmbededFileNames").toString();
    QString writePeakVolume = settings.value("WritePeakVolume").toString();
    settings.endGroup();

    // ==========================================
    // DISCOVERING TARGET TEXT FILES (.TXT)
    // ==========================================
    QStringList nameFilters;
    nameFilters << "*.txt";

    QDirIterator it(wavDir, nameFilters, QDir::Files, QDirIterator::Subdirectories);
    QStringList wavTxtList;

    while (it.hasNext()) {
        wavTxtList << it.next();
    }

    if (wavTxtList.isEmpty())
    {
        emit taskFinished(GlobalErrors::errorToString(ErrorChecks::TextWavFileOpenFailure));
        emit progressUpdated(0);
        return;
    }

    FSBANK_RESULT result;
    int i = 0;

    // ==========================================
    // MAIN REBUILD LOOP
    // ==========================================
    for (QString &wavTxt : wavTxtList)
    {
        // Safe, automatic memory management for the cache directory string
        QByteArray cacheDirArray = cacheDir.toUtf8();
        char* cachedir = cacheDirArray.data();

        result = FSBank_Init(FSBANK_FSBVERSION_FSB5, FSBANK_INIT_GENERATEPROGRESSITEMS, cpuThreads, cachedir);
        if (result != FSBANK_OK) {
            emit updateConsole(FSBank_ErrorString(result));
            errorChecks = ErrorChecks::WriteFailure;
            continue;
        }

        std::vector<FSBANK_SUBSOUND> subsounds;
        QStringList wavFiles = fileio::readTextFileToQStringList(wavTxt);
        QFileInfo wavFileInfo(wavTxt);

        quint32 removePos = wavFileInfo.completeBaseName().length() - 3;
        QString bankName = wavFileInfo.completeBaseName().remove(removePos, 3);
        QString bankFileBasePath = QString("%1%2").arg(bankDir, bankName);
        QString bankFilePath = QString("%1.bank").arg(bankFileBasePath);
        QString passwordTextFile = QDir(bankDir).filePath("password.txt");
        QString passwordBankTextFile = QString("%1.txt").arg(bankFileBasePath);
        QString fsbFilePath = QString("%1%2.fsb").arg(fsbDir, wavFileInfo.completeBaseName());

        QString newLineCheck = (i == 0) ? "" : "\n";
        emit updateConsole(QString("%1Fmod Bank file: %2.bank").arg(newLineCheck, bankName));
        QString _format = "Vorbis";

        if (format == "pcm")
            _format = "PCM";
        else if (format == "fadpcm")
            _format = "FADPCM";

        emit updateConsole(QString("Format: %1").arg(_format));
        emit updateConsole(QString("Thread Count: %1\n").arg(cpuThreads));
        emit updateConsole(QString("ReBuilding %1.bank has started, Please wait.....\n").arg(bankName));

        if (!QFileInfo::exists(QString("%1.bank").arg(bankFileBasePath)))
        {
            emit updateConsole(QString("Aborting bank rebuilding, can't find - %1.bank").arg(bankFileBasePath));
            errorChecks = ErrorChecks::BankFileNotFound;
            result = FSBank_Release();
            if (result != FSBANK_OK) { emit updateConsole(FSBank_ErrorString(result)); errorChecks = ErrorChecks::WriteFailure; }
            continue;
        }

        // ==========================================
        // PREPARING SUBSOUND STRUCTURES
        // ==========================================
        QVector<QByteArray> wavFilePathsBytes;
        wavFilePathsBytes.reserve(wavFiles.size());

        std::vector<char*> wavFilePointers(wavFiles.size());

        for (int j = 0; j < wavFiles.size(); ++j)
        {
            QString wavFilePath = QString("%1%2/%3")
            .arg(wavDir,
                 wavFileInfo.completeBaseName(),
                 wavFiles[j]);

            wavFilePathsBytes.append(wavFilePath.toUtf8());
            wavFilePointers[j] = const_cast<char*>(wavFilePathsBytes.last().constData());

            auto &subsound = subsounds.emplace_back();
            std::memset(&subsound, 0, sizeof(FSBANK_SUBSOUND));

            subsound.numFiles = 1;
            subsound.fileNames = &wavFilePointers[j];
        }

        QByteArray fsbFilePathArray = fsbFilePath.toUtf8();
        char* outputFile = fsbFilePathArray.data();

        // ==========================================
        // ENCRYPTION & PASSWORD HANDLING
        // ==========================================
        QByteArray encryptionKeyArray;
        char* encryption = nullptr;

        if (QFileInfo::exists(passwordTextFile) || QFileInfo::exists(passwordBankTextFile))
        {
            if (QFileInfo::exists(passwordBankTextFile))
                passwordTextFile = passwordBankTextFile;

            QString password = fileio::readTextFileToQStringList(passwordTextFile).constFirst();

            if (password.isEmpty()) {
                emit updateConsole(QString("Password file is empty: %1\n").arg(passwordTextFile));
                errorChecks = ErrorChecks::PasswordEmpty;
                result = FSBank_Release();
                if (result != FSBANK_OK) { emit updateConsole(FSBank_ErrorString(result)); errorChecks = ErrorChecks::WriteFailure; }
                continue;
            }

            encryptionKeyArray = password.toUtf8();
            encryption = encryptionKeyArray.data();
            emit updateConsole(QString("Encrypting bank file with password: %1\n").arg(encryptionKeyArray));
        }

        // ==========================================
        // BUILD FLAG SETTINGS
        // ==========================================
        FSBANK_FORMAT fsbankFormat = FSBANK_FORMAT_VORBIS;

        if (format == "pcm")
            fsbankFormat = FSBANK_FORMAT_PCM;
        else if (format == "fadpcm")
            fsbankFormat = FSBANK_FORMAT_FADPCM;

        FSBANK_BUILDFLAGS fsbankBuildFlags = FSBANK_BUILD_DEFAULT;

        if (defaultSettings == "false")
        {
            if (encodeSyncPoint == "false")
                fsbankBuildFlags |= FSBANK_BUILD_DISABLESYNCPOINTS;

            if (looping == "false")
                fsbankBuildFlags |= FSBANK_BUILD_DONTLOOP;

            if (embededFileNames == "false")
                fsbankBuildFlags |= FSBANK_BUILD_FSB5_DONTWRITENAMES;

            if (writePeakVolume == "true")
                fsbankBuildFlags |= FSBANK_BUILD_WRITEPEAKVOLUME;
        }

        result = FSBank_Build(subsounds.data(), subsounds.size(), fsbankFormat, fsbankBuildFlags, quality, encryption, outputFile);

        if (result != FSBANK_OK)
        {
            emit updateConsole(FSBank_ErrorString(result));
            errorChecks = ErrorChecks::WriteFailure;
            emit progressUpdated(0);

            result = FSBank_Release();
            if (result != FSBANK_OK) { emit updateConsole(FSBank_ErrorString(result)); errorChecks = ErrorChecks::WriteFailure; }
            continue;
        }

        // Run the progress tracker loop
        bankProgress(wavFiles);

        result = FSBank_Release();
        if (result != FSBANK_OK) {
            emit updateConsole(FSBank_ErrorString(result));
            errorChecks = ErrorChecks::WriteFailure;
            continue;
        }

        // ==========================================
        // REBUILD AND AUTOMATIC CLEANUP
        // ==========================================
        bankRebuild(bankFilePath, rebuildDir);
        progressUpdated(0);
        i++;
    }

    // Report final worker results to UI threads
    if (errorChecks == ErrorChecks::Success)
        emit taskFinished(GlobalErrors::errorToString(ErrorChecks::RebSuccess));
    else
        emit taskFinished("Bank Rebuild was unsuccesful !!!!");

    emit progressUpdated(0);
}

ErrorChecks RebuildWorker::bankProgress(const QStringList wavList) {
    const FSBANK_PROGRESSITEM* progressItem = nullptr;

    int index = 0;

    while (FSBank_FetchNextProgressItem(&progressItem) == FSBANK_OK && progressItem != nullptr) {
        QString soundName = "Global";
        if (progressItem->subSoundIndex >= 0 && progressItem->subSoundIndex < wavList.size()) {
            soundName = wavList[progressItem->subSoundIndex];
        }

        switch (progressItem->state) {
        case FSBANK_STATE_PREPROCESSING:
            emit updateConsole(QString("[%1] Preprocessing...").arg(soundName));
            break;
        case FSBANK_STATE_ANALYSING:
            emit updateConsole(QString("[%1] Analysing...").arg(soundName));
            break;
        case FSBANK_STATE_DECODING:
            emit updateConsole(QString("[%1] Decoding...").arg(soundName));
            break;
        case FSBANK_STATE_ENCODING:
            emit updateConsole(QString("[%1] Encoding...").arg(soundName));
            break;
        case FSBANK_STATE_WRITING:
            emit updateConsole(QString("[%1] Writing to disk...").arg(soundName));
            break;

        case FSBANK_STATE_FINISHED: {
            emit updateConsole(QString("[%1] Finished processing successfully.").arg(soundName));

            if (wavList.size() > 0 && progressItem->subSoundIndex >= 0) {
                int totalPercent = 100 * (index + 1) / wavList.size();
                emit progressUpdated(totalPercent);
                index++;
            }
            break;
        }

        case FSBANK_STATE_WARNING: {
            if (progressItem->stateData) {
                auto* warnData = static_cast<const FSBANK_STATEDATA_WARNING*>(progressItem->stateData);
                emit updateConsole(QString("\nWarning on [%1]: %2 (Code: %3)")
                                       .arg(soundName, warnData->warningString, QString::number(warnData->warnCode)));
            } else {
                emit updateConsole(QString("\nWarning, there is an issue with %1").arg(soundName));
            }
            break;
        }

        case FSBANK_STATE_FAILED: {
            if (progressItem->stateData) {
                auto* failData = static_cast<const FSBANK_STATEDATA_FAILED*>(progressItem->stateData);
                emit updateConsole(QString("\nError on [%1]: %2 (Code: %3)")
                                       .arg(soundName, failData->errorString, QString::number(failData->errorCode)));
            } else {
                emit updateConsole(QString("\nError: %1 failed to build.").arg(soundName));
            }
            return ErrorChecks::WriteFailure;
        }

        default:
            emit updateConsole("\nUnknown progress state encountered.");
            break;
        }

        FSBank_ReleaseProgressItem(progressItem);
        progressItem = nullptr;

        QThread::msleep(10);
    }
    return ErrorChecks::Success;
}

ErrorChecks RebuildWorker::bankRebuild(const QString bankFile, const QString buildPath)
{
    // ==========================================
    // INPUT FILE VALIDATION & HEADER PARSING
    // ==========================================
    QFile file(bankFile);
    if (!file.open(QIODevice::ReadOnly)) {
        emit updateConsole(QString("\nError opening file: %1").arg(bankFile));
        return ErrorChecks::BankFileOpenError;
    }

    QDataStream in(&file);
    in.setVersion(QDataStream::Qt_DefaultCompiledVersion);
    in.setByteOrder(QDataStream::LittleEndian);

    // Validate 4-byte RIFF container signature
    const QByteArray magicArray = readBytes(in, 4);
    if (magicArray != "RIFF") {
        emit updateConsole(GlobalErrors::errorToString(ErrorChecks::InvalidRIFF));
        return ErrorChecks::InvalidRIFF;
    }

    // Jump to offset 0x08 and validate 4-byte FEV (FMOD Event File) identifier string
    file.seek(0x08);
    const QByteArray fevStringArray = readBytes(in, 4);
    if (fevStringArray != "FEV ") {
        emit updateConsole(GlobalErrors::errorToString(ErrorChecks::InvalidFEV));
        return ErrorChecks::InvalidFEV;
    }

    // Jump to offset 0x14 and extract structural architecture layout version integer
    file.seek(0x14);
    quint32 version;
    in >> version;
    if (version == 0) {
        emit updateConsole(GlobalErrors::errorToString(ErrorChecks::InvalidVersion));
        return ErrorChecks::InvalidVersion;
    }

    // Jump to offset 0x1C and validate structural sub-container LIST chunk layout marker
    file.seek(0x1c);
    const QByteArray listStringArray = readBytes(in, 4);
    if (listStringArray != "LIST") {
        emit updateConsole(GlobalErrors::errorToString(ErrorChecks::InvalidLIST));
        return ErrorChecks::InvalidLIST;
    }

    // Skip ahead past size field to target specific nested structural metadata definitions
    file.seek(file.pos() + 0x04);
    const QByteArray projStringArray = readBytes(in, 4);
    if (projStringArray != "PROJ") {
        emit updateConsole(GlobalErrors::errorToString(ErrorChecks::InvalidPROJ));
        return ErrorChecks::InvalidPROJ;
    }

    // Validate target audio file index block marker token element string identifier
    const QByteArray BnkiStringArray = readBytes(in, 4);
    if (BnkiStringArray != "BNKI") {
        emit updateConsole(GlobalErrors::errorToString(ErrorChecks::InvalidBNKI));
        return ErrorChecks::InvalidBNKI;
    }

    // ==========================================
    // CHUNK LAYOUT PARSING & OFFSET SCANNING
    // ==========================================
    QVector<quint32> sndh_fsbOffset, sndh_fsbSize, snd_location, snd_buffer;
    quint32 chunk_size, sndh_unknown = 0, fsbCount = 1, sndh_location = 0;

    in >> chunk_size;
    file.seek(file.pos() + chunk_size);

    sndh_fsbOffset.resize(1);
    sndh_fsbOffset[0] = 0;

    sndh_fsbSize.resize(1);
    sndh_fsbSize[0] = 0;

    snd_location.resize(1);
    snd_location[0] = 0;

    while (snd_location[0] == 0 && file.pos() < file.size()) {
        quint32 chunk_type;
        in >> chunk_type;
        in >> chunk_size;

        if (chunk_type == 0xFFFFFFFF || chunk_size == 0xFFFFFFFF) {
            emit updateConsole(GlobalErrors::errorToString(ErrorChecks::InvalidChunk));
            return ErrorChecks::InvalidChunk;
        }

        switch(chunk_type)
        {
        case 0x48444E53: /* "SNDH" - Sound Header containing sound block arrays */
        {
            fsbCount = (chunk_size - 4) / 8;

            sndh_fsbOffset.resize(fsbCount);
            sndh_fsbSize.resize(fsbCount);

            in >> sndh_unknown;
            sndh_location = file.pos();

            for (quint32 j = 0; j < fsbCount; j++)
            {
                in >> sndh_fsbOffset[j];
                in >> sndh_fsbSize[j];
            }
            continue;
        }
        case 0x4C425453: /* "STBL" - String Table block sequence wrapper */
        {
            quint64 currentPos = file.pos();

            if (chunk_size != 0)
            {
                file.seek(currentPos + chunk_size);
                quint32 chunkTypeHash = 0;
                in >> chunkTypeHash;

                switch(chunkTypeHash)
                {
                case 0x20444E53: /* "SND " */
                case 0x48534148: /* "HASH" */
                    break;
                default:
                    chunk_size += 1;
                    break;
                }
            }
            file.seek(currentPos + chunk_size);
            continue;
        }
        case 0x20444E53: /* "SND " - Sound data chunk data definition area */
        {
            snd_location.resize(fsbCount);
            snd_location[0] = file.pos() - 8;
            snd_buffer.resize(fsbCount);
            snd_buffer[0] = chunk_size - sndh_fsbSize[0];

            if (fsbCount > 1)
            {
                for (quint32 j = 0; j < fsbCount - 1; j++)
                {
                    snd_location[j + 1] = sndh_fsbOffset[j] + sndh_fsbSize[j];
                    if (snd_location[j + 1] % 2 != 0)
                        snd_location[j + 1] += 1; // RIFF 2-byte alignment
                    file.seek(snd_location[j + 1] + 4);
                    quint32 _chunk_size = 0;
                    in >> _chunk_size;
                    snd_buffer[j + 1] = _chunk_size - sndh_fsbSize[j + 1];
                }
            }
            break;
        }
        }

        file.seek(file.pos() + chunk_size);
    }

    QString bankName = file.fileName();
    if (sndh_fsbOffset[0] == 0 || sndh_fsbSize[0] == 0) {
        emit updateConsole(QString("%1%2").arg(GlobalErrors::errorToString(ErrorChecks::RebSndhOffsetSizeError), bankName));
        return ErrorChecks::RebSndhOffsetSizeError;
    }
    if (sndh_location == 0) {
        emit updateConsole(QString("%1%2").arg(GlobalErrors::errorToString(ErrorChecks::RebSndhLocationError), bankName));
        return ErrorChecks::RebSndhLocationError;
    }
    if (snd_location[0] == 0) {
        emit updateConsole(QString("%1%2").arg(GlobalErrors::errorToString(ErrorChecks::RebSndLocationError), bankName));
        return ErrorChecks::RebSndLocationError;
    }

    // 1. Read everything BEFORE the first SND chunk
    file.seek(0);
    QByteArray bankHeader = readBytes(in, snd_location[0]);

    // 2. Preserve any trailing chunks AFTER the last original FSB block (e.g., HASH chunk)
    quint64 lastOriginalEnd = sndh_fsbOffset[fsbCount - 1] + sndh_fsbSize[fsbCount - 1];
    if (lastOriginalEnd % 2 != 0 && lastOriginalEnd < static_cast<quint64>(file.size())) {
        lastOriginalEnd += 1; // Account for original RIFF pad byte
    }
    QByteArray trailingData;
    if (lastOriginalEnd < static_cast<quint64>(file.size())) {
        file.seek(lastOriginalEnd);
        trailingData = readBytes(in, file.size() - lastOriginalEnd);
    }
    file.close();

    // ==========================================
    // AUTOMATIC TIMELINE DURATION PATCHING
    // ==========================================
    QSettings settings(QString("%1/config.ini").arg(QCoreApplication::applicationDirPath()), QSettings::IniFormat);
    settings.beginGroup("Directorys");
    QString wavDir = QString("%1/").arg(fileio::resolveFolderPath(settings.value("WavDir").toString()));
    settings.endGroup();

    QFileInfo bInfo(bankName);
    QString baseBank = bInfo.completeBaseName();

    for (quint32 i = 0; i < fsbCount; i++) {
        QString subFolder = QString("%1%2[%3]/").arg(wavDir, baseBank, QString::number(i));
        QString metaPath = QString("%1%2[%3].meta").arg(subFolder, baseBank, QString::number(i));
        if (!QFileInfo::exists(metaPath)) continue;

        QStringList metaLines = fileio::readTextFileToQStringList(metaPath);
        for (const QString &line : metaLines) {
            QStringList parts = line.split("|");
            if (parts.size() != 2) continue;

            quint32 oldMs = parts[1].toUInt();
            quint32 newMs = getWavDurationMs(subFolder + parts[0]);
            if (newMs > oldMs) {
                emit updateConsole(QString("Extending event timeline for %1: %2 ms -> %3 ms")
                                       .arg(parts[0], QString::number(oldMs), QString::number(newMs)));
                patchEventDurations(bankHeader, oldMs, newMs);
            }
        }
    }

    // ==========================================
    // TARGET FILE PREPARATION & SIZE MAPPING
    // ==========================================
    QFileInfo fileInfo(bankName);
    QString bankNameTmp = fileInfo.fileName();
    QFile bankoutFile(buildPath + bankNameTmp);
    if (!bankoutFile.open(QIODevice::WriteOnly)) {
        emit updateConsole(QString("\nRebuilding Bank Error, writing to: %1%2").arg(buildPath, bankNameTmp));
        return ErrorChecks::WriteFailure;
    }

    bankoutFile.write(bankHeader);

    QVector<quint32> fsbSizes(fsbCount, 0);
    QString baseNameNoExt = bankNameTmp;
    baseNameNoExt.chop(5); // remove ".bank"
    QString fsbFileName = QString("%1/fsb/%2").arg(QCoreApplication::applicationDirPath(), baseNameNoExt);

    for (quint32 i = 0; i < fsbCount; i++)
    {
        QString fsbFilePath = QString("%1[%2].fsb").arg(fsbFileName).arg(i);
        QFileInfo fsbInfo(fsbFilePath);

        if (fsbInfo.exists()) {
            fsbSizes[i] = static_cast<quint32>(fsbInfo.size());
        } else {
            emit updateConsole(QString("%1%2").arg(GlobalErrors::errorToString(ErrorChecks::RebNoFSBFound), fsbFilePath));
            return ErrorChecks::RebNoFSBFound;
        }
    }

    // Recalculate exact SNDH offsets including 2-byte RIFF padding
    quint32 currentOffset = snd_location[0];
    for (quint32 i = 0; i < fsbCount; i++)
    {
        sndh_fsbOffset[i] = currentOffset + 8 + snd_buffer[i];
        quint32 chunkDataSize = snd_buffer[i] + fsbSizes[i];
        currentOffset += 8 + chunkDataSize;
        if (chunkDataSize % 2 != 0) {
            currentOffset += 1; // RIFF even-byte alignment
        }
    }

    // ==========================================
    // HEADER INJECTION & AUDIO RE-ASSEMBLY
    // ==========================================
    bankoutFile.seek(sndh_location);
    for (quint32 i = 0; i < fsbCount; i++)
    {
        bankoutFile.write(reinterpret_cast<const char*>(&sndh_fsbOffset[i]), 4);
        bankoutFile.write(reinterpret_cast<const char*>(&fsbSizes[i]), 4);
    }

    bankoutFile.flush();
    bankoutFile.seek(snd_location[0]);

    for (quint32 i = 0; i < fsbCount; i++)
    {
        QString fsbFilePath = QString("%1[%2].fsb").arg(fsbFileName, QString::number(i));
        QFile fsbInFile(fsbFilePath);
        if (!fsbInFile.open(QIODevice::ReadOnly)) {
            emit updateConsole(QString("\nRebuilding Bank Error, reading: %1").arg(fsbFilePath));
            return ErrorChecks::NoFSBFoundInBank;
        }

        QDataStream fsbIn(&fsbInFile);
        fsbIn.setVersion(QDataStream::Qt_DefaultCompiledVersion);
        fsbIn.setByteOrder(QDataStream::LittleEndian);

        bankoutFile.write("SND ");
        quint32 fsbTmpSize = fsbSizes[i] + snd_buffer[i];
        bankoutFile.write(reinterpret_cast<const char*>(&fsbTmpSize), 4);

        if (snd_buffer[i] != 0) {
            QByteArray buffer(snd_buffer[i], '\0');
            bankoutFile.write(buffer);
        }

        quint32 chunkCount = fileio::chunkAmount(fsbSizes[i]);
        std::vector _chunkSizes = fileio::chunkSizes(fsbSizes[i], chunkCount);

        for (unsigned int k = 0; k < chunkCount; k++) {
            QByteArray fsbBuffer = readBytes(fsbIn, _chunkSizes[k]);
            bankoutFile.write(fsbBuffer);
        }

        // Write 1-byte RIFF alignment pad if chunk size is odd
        if (fsbTmpSize % 2 != 0) {
            char pad = 0;
            bankoutFile.write(&pad, 1);
        }

        fsbInFile.close();
    }

    // Re-append preserved trailing chunks (e.g., HASH)
    if (!trailingData.isEmpty()) {
        bankoutFile.write(trailingData);
    }

    // Patch global RIFF size metadata at offset 0x04
    quint32 headerSize = static_cast<quint32>(bankoutFile.size() - 8);
    bankoutFile.seek(4);
    bankoutFile.write(reinterpret_cast<const char*>(&headerSize), 4);

    bankoutFile.flush();
    bankoutFile.close();

    return ErrorChecks::Success;
}

QByteArray RebuildWorker::readBytes(QDataStream &in, int size) {
    QByteArray buffer(size, 0);
    in.readRawData(buffer.data(), size);
    return buffer;
}
