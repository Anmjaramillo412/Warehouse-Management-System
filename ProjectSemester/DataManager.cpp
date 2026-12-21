#include "DataManager.h"
#include <xlnt/xlnt.hpp>
#include <iostream>
#include <filesystem>
#include <algorithm>
#include <sstream>
#include <fstream>
#include <limits>
#include <ctime>
#include <chrono>
#include <iomanip>
#include <vector>
using namespace std;


// ================================================================
// FIELD SANITIZING (for the packed "Additional Suppliers" cell)
// ================================================================
// That one cell packs several Supplier entries as
// "Name,PartNumber~Name,PartNumber" - a comma or "~" inside a
// Supplier name or Part Number would be misread as a separator, so
// strip them here the same way ProcurementManager sanitizes its own
// packed fields.

namespace
{
    string sanitizePackedField(const string& value)
    {
        string result = value;

        replace(result.begin(), result.end(), ',', ';');
        replace(result.begin(), result.end(), '~', ' ');

        return result;
    }
}


// ================================================================
// CONSTRUCTOR
// ================================================================

DataManager::DataManager(string file, string configFile)
{
    filename = file;
    configFilename = configFile;
    movementLogger = nullptr;

    // On by default, so a fresh setup never risks losing data simply
    // because nobody has visited Data Management Settings yet.
    autoSaveAndLoad = true;

    // Empty until set once from Data Management Settings.
    documentsFolder = "";

    loadConfig();
}

// ================================================================
// SET MOVEMENT LOGGER
// ================================================================

void DataManager::setMovementLogger(
    MovementLogger* logger)
{
    movementLogger = logger;
}

// ================================================================
// AUTO SAVE AND LOAD CONFIGURATION
// ================================================================
// Plain text config file, a single "0" or "1".

bool DataManager::getAutoSaveAndLoad() const
{
    return autoSaveAndLoad;
}


bool DataManager::setAutoSaveAndLoad(bool enabled)
{
    autoSaveAndLoad = enabled;

    saveConfig();

    return true;
}


// ================================================================
// DOCUMENTS FOLDER CONFIGURATION
// ================================================================
// Plain text config file, line 1 the "0"/"1" above, line 2 this
// folder path (may be empty - not configured yet).

string DataManager::getDocumentsFolder() const
{
    return documentsFolder;
}


bool DataManager::setDocumentsFolder(const string& folder)
{
    documentsFolder = folder;

    saveConfig();

    return true;
}


void DataManager::saveConfig()
{
    ofstream file(configFilename);

    if (!file.is_open())
    {
        return;
    }

    file << (autoSaveAndLoad ? 1 : 0) << endl;

    file << documentsFolder << endl;

    file.close();
}


void DataManager::loadConfig()
{
    ifstream file(configFilename);

    if (!file.is_open())
    {
        // No config file yet - keep the defaults set in the
        // constructor.

        return;
    }

    int value = -1;

    file >> value;

    if (value == 0 || value == 1)
    {
        autoSaveAndLoad = (value == 1);
    }

    // Consume the rest of line 1 (the newline after the digit) before
    // reading line 2 as a whole line - a folder path may contain
    // spaces (e.g. "C:\Users\ajaramillo\4Tex Documents").

    file.ignore(
        numeric_limits<streamsize>::max(),
        '\n');

    string folderLine;

    if (getline(file, folderLine))
    {
        documentsFolder = folderLine;
    }

    file.close();
}

// ================================================================
// LAST SAVE ERROR
// ================================================================

string DataManager::getLastSaveError() const
{
    return lastSaveError;
}


// ================================================================
// SAVE
// ================================================================

bool DataManager::save(
    MaterialManager& materialManager,
    SupplierManager& supplierManager,
    WarehouseManager& warehouseManager,
    ProductManager& productManager)
{
    try
    {
        // ------------------------------------------------
        // Make sure the target directory exists
        // (e.g. "data/") before xlnt tries to write to it
        // ------------------------------------------------

        std::filesystem::path targetPath(filename);

        if (targetPath.has_parent_path())
        {
            std::filesystem::create_directories(
                targetPath.parent_path());
        }

        lastSaveError = "";


        // ------------------------------------------------
        // SAFETY NET 1: back up the existing file
        // ------------------------------------------------
        // One backup on the first save of every program run, then at
        // most one every 30 minutes (auto save would otherwise create
        // one per click and push the useful ones out). The newest 50
        // are kept in "backups/" next to the data file.

        bool fileHasData =
            std::filesystem::exists(targetPath) &&
            std::filesystem::file_size(targetPath) > 0;

        if (fileHasData)
        {
            try
            {
                static bool firstSaveOfRun = true;

                std::filesystem::path backupDir =
                    targetPath.parent_path() / "backups";

                std::filesystem::create_directories(backupDir);

                std::vector<std::filesystem::path> backups;

                for (const auto& entry :
                    std::filesystem::directory_iterator(backupDir))
                {
                    if (entry.is_regular_file() &&
                        entry.path().extension() ==
                        targetPath.extension())
                    {
                        backups.push_back(entry.path());
                    }
                }

                sort(backups.begin(), backups.end());

                bool backupDue = firstSaveOfRun || backups.empty();

                if (!backupDue)
                {
                    auto age =
                        std::filesystem::file_time_type::clock::now() -
                        std::filesystem::last_write_time(backups.back());

                    backupDue =
                        age > std::chrono::minutes(30);
                }

                if (backupDue)
                {
                    time_t now = time(nullptr);
                    tm localTime{};

#ifdef _WIN32
                    localtime_s(&localTime, &now);
#else
                    localtime_r(&now, &localTime);
#endif

                    ostringstream stamp;
                    stamp << put_time(&localTime, "%Y%m%d_%H%M%S");

                    std::filesystem::path backupFile =
                        backupDir /
                        (targetPath.stem().string() + "_" +
                            stamp.str() +
                            targetPath.extension().string());

                    std::filesystem::copy_file(
                        targetPath,
                        backupFile,
                        std::filesystem::copy_options::overwrite_existing);

                    backups.push_back(backupFile);

                    sort(backups.begin(), backups.end());

                    while (backups.size() > 50)
                    {
                        std::filesystem::remove(backups.front());
                        backups.erase(backups.begin());
                    }

                    firstSaveOfRun = false;
                }
            }
            catch (const exception& backupError)
            {
                cout << "Warning: could not create backup: "
                    << backupError.what() << endl;
            }
        }


        // ------------------------------------------------
        // SAFETY NET 2: never replace a file that has data with
        // an empty one
        // ------------------------------------------------
        // Happens when nothing was loaded at startup (e.g. Auto Save
        // and Load Data is off) and Save Data / Exit is pressed:
        // the empty memory would wipe the whole Excel file.

        bool memoryIsEmpty =
            materialManager.getMaterials().empty() &&
            supplierManager.getSuppliers().empty() &&
            warehouseManager.getWarehouses().empty() &&
            productManager.getProducts().empty();

        if (fileHasData && memoryIsEmpty)
        {
            lastSaveError =
                "Save blocked: the program has no data in memory "
                "(nothing was loaded), but the data file already "
                "contains data. Use Load Data first, so the file is "
                "not overwritten with an empty one.";

            cout << endl << lastSaveError << endl;

            return false;
        }


        xlnt::workbook workbook;


        // ========================================================
        // MATERIALS SHEET
        // ========================================================

        xlnt::worksheet materialsSheet =
            workbook.active_sheet();

        materialsSheet.title("Materials");


        materialsSheet.cell("A1").value("Material ID");
        materialsSheet.cell("B1").value("Name");
        materialsSheet.cell("C1").value("Description");
        materialsSheet.cell("D1").value("UoM");
        materialsSheet.cell("E1").value("Category");
        materialsSheet.cell("F1").value("Type");
        materialsSheet.cell("G1").value("Drawing Number");
        materialsSheet.cell("H1").value("Manufacturer");
        materialsSheet.cell("I1").value("Manufacturer Part Number");
        materialsSheet.cell("J1").value("Supplier");
        materialsSheet.cell("K1").value("Supplier Part Number");
        materialsSheet.cell("L1").value("Photo");
        materialsSheet.cell("M1").value("Active");
        materialsSheet.cell("N1").value("Additional Suppliers");
        materialsSheet.cell("O1").value("Drawing Version");


        int materialRow = 2;


        const vector<unique_ptr<Material>>& materials =
            materialManager.getMaterials();


        for (const auto& material : materials)
        {
            materialsSheet.cell(
                "A" + to_string(materialRow))
                .value(material->getID());

            materialsSheet.cell(
                "B" + to_string(materialRow))
                .value(material->getName());

            materialsSheet.cell(
                "C" + to_string(materialRow))
                .value(material->getDescription());

            materialsSheet.cell(
                "D" + to_string(materialRow))
                .value(material->getUoM());

            materialsSheet.cell(
                "E" + to_string(materialRow))
                .value(material->getCategory());

            materialsSheet.cell(
                "F" + to_string(materialRow))
                .value(
                    Material::materialTypeToString(
                        material->getType()));

            materialsSheet.cell(
                "G" + to_string(materialRow))
                .value(material->getDrawingNumber());

            materialsSheet.cell(
                "H" + to_string(materialRow))
                .value(material->getManufacturer());

            materialsSheet.cell(
                "I" + to_string(materialRow))
                .value(material->getManufacturerPartNumber());

            materialsSheet.cell(
                "J" + to_string(materialRow))
                .value(
                    material->getSupplier() != nullptr
                    ? material->getSupplier()->getName()
                    : "");

            materialsSheet.cell(
                "K" + to_string(materialRow))
                .value(material->getSupplierPartNumber());

            materialsSheet.cell(
                "L" + to_string(materialRow))
                .value(material->getPhotoPath());

            materialsSheet.cell(
                "M" + to_string(materialRow))
                .value(
                    material->isActive()
                    ? "YES"
                    : "NO");

            // Additional (non-primary) Suppliers, each as
            // "Name,Supplier Part Number", joined by "~" - same
            // convention as Procurement's receipts field.
            string additionalSuppliersField = "";

            const auto& additionalSuppliers =
                material->getAdditionalSuppliers();

            for (size_t i = 0; i < additionalSuppliers.size(); i++)
            {
                if (i > 0)
                {
                    additionalSuppliersField += "~";
                }

                additionalSuppliersField +=
                    sanitizePackedField(
                        additionalSuppliers[i].supplier != nullptr
                        ? additionalSuppliers[i].supplier->getName()
                        : "") +
                    "," +
                    sanitizePackedField(
                        additionalSuppliers[i].supplierPartNumber);
            }

            materialsSheet.cell(
                "N" + to_string(materialRow))
                .value(additionalSuppliersField);

            materialsSheet.cell(
                "O" + to_string(materialRow))
                .value(material->getDrawingVersion());

            materialRow++;
        }


        // ========================================================
        // SUPPLIERS SHEET
        // ========================================================

        xlnt::worksheet suppliersSheet =
            workbook.create_sheet();

        suppliersSheet.title("Suppliers");

        suppliersSheet.cell("A1").value("Name");
        suppliersSheet.cell("B1").value("Address");
        suppliersSheet.cell("C1").value("Country");
        suppliersSheet.cell("D1").value("Contact Name");
        suppliersSheet.cell("E1").value("Contact Email");
        suppliersSheet.cell("F1").value("Website");
        suppliersSheet.cell("G1").value("Ordering Methods");
        suppliersSheet.cell("H1").value("Payment Method");
        suppliersSheet.cell("I1").value("Lead Time (weeks)");
        suppliersSheet.cell("J1").value("Internal Supplier");
        suppliersSheet.cell("K1").value("Other Names");


        int supplierRow = 2;


        const vector<unique_ptr<Supplier>>& suppliers =
            supplierManager.getSuppliers();


        for (const auto& supplier : suppliers)
        {
            suppliersSheet.cell(
                "A" + to_string(supplierRow))
                .value(supplier->getName());

            suppliersSheet.cell(
                "B" + to_string(supplierRow))
                .value(supplier->getAddress());

            suppliersSheet.cell(
                "C" + to_string(supplierRow))
                .value(supplier->getCountry());

            suppliersSheet.cell(
                "D" + to_string(supplierRow))
                .value(supplier->getContactName());

            suppliersSheet.cell(
                "E" + to_string(supplierRow))
                .value(supplier->getContactEmail());

            suppliersSheet.cell(
                "F" + to_string(supplierRow))
                .value(supplier->getWebsite());

            suppliersSheet.cell(
                "G" + to_string(supplierRow))
                .value(
                    Supplier::orderingMethodsToString(
                        supplier->getOrderingMethods()));

            suppliersSheet.cell(
                "H" + to_string(supplierRow))
                .value(supplier->getPaymentMethod());

            suppliersSheet.cell(
                "I" + to_string(supplierRow))
                .value(supplier->getLeadTimeWeeks());

            suppliersSheet.cell(
                "J" + to_string(supplierRow))
                .value(
                    supplier->getIsInternal()
                    ? "YES"
                    : "NO");

            // Other Names (column K): "Name,Note" entries joined by "~"
            string aliasesField = "";

            for (const auto& alias : supplier->getAliases())
            {
                if (!aliasesField.empty())
                {
                    aliasesField += "~";
                }

                aliasesField +=
                    sanitizePackedField(alias.name) + "," +
                    sanitizePackedField(alias.note);
            }

            suppliersSheet.cell(
                "K" + to_string(supplierRow))
                .value(aliasesField);

            supplierRow++;
        }


        // ========================================================
        // WAREHOUSES SHEET
        // ========================================================

        xlnt::worksheet warehousesSheet =
            workbook.create_sheet();
        warehousesSheet.title("Warehouses");

        warehousesSheet.cell("A1")
            .value("Warehouse ID");

        warehousesSheet.cell("B1")
            .value("Warehouse Name");


        int warehouseRow = 2;


        vector<Warehouse*>& warehouses =
            warehouseManager.getWarehouses();


        for (const Warehouse* warehouse : warehouses)
        {
            warehousesSheet.cell(
                "A" + to_string(warehouseRow))
                .value(warehouse->getID());

            warehousesSheet.cell(
                "B" + to_string(warehouseRow))
                .value(warehouse->getName());

            warehouseRow++;
        }

        // ========================================================
        // PRODUCTS SHEET
        // ========================================================

        xlnt::worksheet productsSheet =
            workbook.create_sheet();

        productsSheet.title("Products");


        productsSheet.cell("A1")
            .value("Product ID");

        productsSheet.cell("B1")
            .value("Name");

        productsSheet.cell("C1")
            .value("Description");

        productsSheet.cell("D1")
            .value("Main Warehouse ID");

        productsSheet.cell("E1")
            .value("Safety Stock");


        int productRow = 2;


        const auto& products =
            productManager.getProducts();


        for (const auto& product : products)
        {
            productsSheet.cell(
                "A" + to_string(productRow))
                .value(product->getID());

            productsSheet.cell(
                "B" + to_string(productRow))
                .value(product->getName());

            productsSheet.cell(
                "C" + to_string(productRow))
                .value(product->getDescription());

            productsSheet.cell(
                "D" + to_string(productRow))
                .value(product->getMainWarehouseID());

            // Own Safety Stock; blank = use the default
            if (product->getSafetyStockUnits() > 0)
            {
                productsSheet.cell(
                    "E" + to_string(productRow))
                    .value(product->getSafetyStockUnits());
            }

            productRow++;
        }

        // ========================================================
        // BOM SHEET
        // ========================================================

        xlnt::worksheet bomSheet =
            workbook.create_sheet();

        bomSheet.title("BOM");


        bomSheet.cell("A1")
            .value("Product ID");

        bomSheet.cell("B1")
            .value("Material ID");

        bomSheet.cell("C1")
            .value("Quantity");

        bomSheet.cell("D1")
            .value("Spare Part");


        int bomRow = 2;


        for (const auto& product : products)
        {
            for (const auto& item :
                product->getBOM())
            {
                bomSheet.cell(
                    "A" + to_string(bomRow))
                    .value(product->getID());

                bomSheet.cell(
                    "B" + to_string(bomRow))
                    .value(item.materialID);

                bomSheet.cell(
                    "C" + to_string(bomRow))
                    .value(roundQty(item.quantity));

                // "Yes" for a spare part (cost only, never issued
                // from stock); empty for a normal BOM line
                if (item.sparePart)
                {
                    bomSheet.cell(
                        "D" + to_string(bomRow))
                        .value("Yes");
                }

                bomRow++;
            }
        }

        // ========================================================
        // INVENTORY SHEET
        // ========================================================

        xlnt::worksheet inventorySheet =
            workbook.create_sheet();
        inventorySheet.title("Inventory");

        inventorySheet.cell("A1")
            .value("Warehouse ID");

        inventorySheet.cell("B1")
            .value("Material ID");

        inventorySheet.cell("C1")
            .value("Quantity");


        int inventoryRow = 2;


        for (const Warehouse* warehouse : warehouses)
        {
            WarehouseNode* node =
                warehouse->getHead();


            while (node != nullptr)
            {
                inventorySheet.cell(
                    "A" + to_string(inventoryRow))
                    .value(warehouse->getID());

                inventorySheet.cell(
                    "B" + to_string(inventoryRow))
                    .value(
                        node->material->getID());

                inventorySheet.cell(
                    "C" + to_string(inventoryRow))
                    .value(roundQty(node->quantity));


                inventoryRow++;

                node = node->next;
            }
        }


        // ========================================================
        // SAVE FILE
        // ========================================================

        workbook.save(filename);

        // ------------------------------------------------
        // Log data save
        // ------------------------------------------------

                if (movementLogger != nullptr)
                {
                    movementLogger->logSystemEvent(
                        "DATA SAVE",
                        "File: " + filename);
                }

        return true;
    }
    catch (const exception& e)
    {
        cout << endl;

        cout << "Error saving Excel file: "
            << e.what()
            << endl;

        return false;
    }
}

// ================================================================
// LOAD
// ================================================================

bool DataManager::load(
    MaterialManager& materialManager,
    SupplierManager& supplierManager,
    WarehouseManager& warehouseManager,
    ProductManager& productManager)
{
    try
    {
        // ========================================================
        // OPEN WORKBOOK
        // ========================================================

        xlnt::workbook workbook;

        workbook.load(filename);


        // ========================================================
        // CLEAR CURRENT DATA
        // ========================================================

        materialManager.clear();
        supplierManager.clear();
        productManager.clear();


        // Delete existing warehouses

        vector<Warehouse*>& currentWarehouses =
            warehouseManager.getWarehouses();


        for (Warehouse* warehouse : currentWarehouses)
        {
            delete warehouse;
        }

        currentWarehouses.clear();


        // ========================================================
        // LOAD SUPPLIERS
        // (must happen before Materials, which reference them)
        // ========================================================

        if (!workbook.contains("Suppliers"))
        {
            cout << endl;

            cout << "Suppliers sheet not found."
                << endl;
        }
        else
        {
            xlnt::worksheet suppliersSheet =
                workbook.sheet_by_title("Suppliers");


            for (auto row : suppliersSheet.rows(false))
            {
                if (row[0].row() == 1)
                {
                    continue;
                }


                string name =
                    row[0].value<string>();


                if (name.empty())
                {
                    continue;
                }


                string address =
                    row[1].value<string>();

                string country =
                    row[2].value<string>();

                string contactName =
                    row[3].value<string>();

                string contactEmail =
                    row[4].value<string>();

                string website =
                    row[5].value<string>();

                string orderingMethodsValue =
                    row[6].value<string>();

                string paymentMethod =
                    row[7].value<string>();

                int leadTimeWeeks =
                    row[8].value<int>();

                // Internal Supplier (column J) is a newer column -
                // older data files saved before this feature existed
                // won't have it, so default to "not internal"
                // instead of failing to load the whole row.

                bool isInternal = false;

                try
                {
                    string internalValue =
                        row[9].value<string>();

                    isInternal = (internalValue == "YES");
                }
                catch (...)
                {
                    isInternal = false;
                }


                Supplier supplier(
                    name,
                    address,
                    country,
                    contactName,
                    contactEmail,
                    website,
                    Supplier::orderingMethodsFromString(
                        orderingMethodsValue),
                    paymentMethod,
                    leadTimeWeeks,
                    isInternal);

                // Other Names (column K) - newer column, an older
                // file has no such cell
                if (row.length() > 10)
                {
                    string aliasesValue =
                        row[10].value<string>();

                    vector<SupplierAlias> loadedAliases;

                    stringstream aliasStream(aliasesValue);

                    string aliasEntry;

                    while (getline(aliasStream, aliasEntry, '~'))
                    {
                        if (aliasEntry.empty())
                        {
                            continue;
                        }

                        size_t comma = aliasEntry.find(',');

                        SupplierAlias alias;

                        alias.name = aliasEntry.substr(0, comma);

                        alias.note = comma == string::npos ?
                            "" : aliasEntry.substr(comma + 1);

                        if (!alias.name.empty())
                        {
                            loadedAliases.push_back(alias);
                        }
                    }

                    supplier.setAliases(loadedAliases);
                }


                if (!supplierManager.createSupplier(supplier))
                {
                    cout << endl;

                    cout << "Warning: Could not load supplier "
                        << name
                        << endl;
                }
            }
        }


        // ========================================================
        // LOAD MATERIALS
        // ========================================================

        if (!workbook.contains("Materials"))
        {
            cout << endl;

            cout << "Materials sheet not found."
                << endl;

            return false;
        }


        xlnt::worksheet materialsSheet =
            workbook.sheet_by_title("Materials");


        for (auto row : materialsSheet.rows(false))
        {
            if (row[0].row() == 1)
            {
                continue;
            }


            string id =
                row[0].value<string>();


            if (id.empty())
            {
                continue;
            }


            string name =
                row[1].value<string>();

            string description =
                row[2].value<string>();

            string uom =
                row[3].value<string>();

            string category =
                row[4].value<string>();

            string typeValue =
                row[5].value<string>();

            string drawingNumber =
                row[6].value<string>();

            string manufacturer =
                row[7].value<string>();

            string manufacturerPartNumber =
                row[8].value<string>();

            string supplierName =
                row[9].value<string>();

            string supplierPartNumber =
                row[10].value<string>();

            string photoPath =
                row[11].value<string>();

            string activeValue =
                row[12].value<string>();


            bool active =
                (activeValue == "YES");


            // "Additional Suppliers" (column N) is a newer column -
            // an older file simply has nothing written in that cell,
            // which xlnt reads back as an empty string (same as any
            // other column here, none of which are length-guarded).
            string additionalSuppliersField =
                row[13].value<string>();

            // "Drawing Version" (column O) is newer still - unlike N,
            // this guards row.length() first, since a file saved
            // before this column existed has no column O at all in
            // its own dimension (not just an empty cell), and reading
            // past a row's actual length is not safe to assume works.
            string drawingVersion =
                (row.length() > 14) ?
                row[14].value<string>() : "";


            Supplier* supplier =
                supplierName.empty()
                ? nullptr
                : supplierManager.findSupplier(supplierName);


            if (!supplierName.empty() && supplier == nullptr)
            {
                cout << endl;

                cout << "Warning: Supplier "
                    << supplierName
                    << " not found for material "
                    << id
                    << endl;
            }


            vector<MaterialSupplierLink> additionalSuppliers;

            if (!additionalSuppliersField.empty())
            {
                stringstream additionalStream(
                    additionalSuppliersField);

                string entry;

                while (getline(additionalStream, entry, '~'))
                {
                    if (entry.empty())
                    {
                        continue;
                    }

                    size_t commaPosition =
                        entry.find(',');

                    string additionalSupplierName =
                        commaPosition == string::npos ?
                        entry : entry.substr(0, commaPosition);

                    string additionalPartNumber =
                        commaPosition == string::npos ?
                        "" : entry.substr(commaPosition + 1);

                    Supplier* additionalSupplier =
                        supplierManager.findSupplier(
                            additionalSupplierName);

                    if (additionalSupplier == nullptr)
                    {
                        cout << endl;

                        cout << "Warning: Additional Supplier "
                            << additionalSupplierName
                            << " not found for material "
                            << id
                            << endl;

                        continue;
                    }

                    MaterialSupplierLink link;

                    link.supplier = additionalSupplier;
                    link.supplierPartNumber = additionalPartNumber;

                    additionalSuppliers.push_back(link);
                }
            }


            Material material(
                id,
                name,
                description,
                uom,
                category,
                Material::materialTypeFromString(typeValue),
                drawingNumber,
                drawingVersion,
                manufacturer,
                manufacturerPartNumber,
                supplier,
                supplierPartNumber,
                photoPath,
                active);

            material.setAdditionalSuppliers(
                additionalSuppliers);


            if (!materialManager.createMaterial(material))
            {
                cout << endl;

                cout << "Warning: Could not load material "
                    << id
                    << endl;
            }
        }


        // ========================================================
        // LOAD WAREHOUSES
        // ========================================================

        if (!workbook.contains("Warehouses"))
        {
            cout << endl;

            cout << "Warehouses sheet not found."
                << endl;
        }
        else
        {
            xlnt::worksheet warehousesSheet =
                workbook.sheet_by_title("Warehouses");


            for (auto row :
                warehousesSheet.rows(false))
            {
                if (row[0].row() == 1)
                {
                    continue;
                }


                int warehouseID =
                    row[0].value<int>();


                string warehouseName =
                    row[1].value<string>();


                warehouseManager.createWarehouse(
                    warehouseID,
                    warehouseName);
            }
        }

        // ========================================================
        // LOAD INVENTORY
        // ========================================================

        if (!workbook.contains("Inventory"))
        {
            cout << endl;

            cout << "Inventory sheet not found."
                << endl;
        }
        else
        {
            xlnt::worksheet inventorySheet =
                workbook.sheet_by_title("Inventory");


            for (auto row :
                inventorySheet.rows(false))
            {
                if (row[0].row() == 1)
                {
                    continue;
                }


                int warehouseID =
                    row[0].value<int>();


                string materialID =
                    row[1].value<string>();


                double quantity =
                    roundQty(row[2].value<double>());


                Warehouse* warehouse =
                    warehouseManager.findWarehouse(
                        warehouseID);


                Material* material =
                    materialManager.findMaterial(
                        materialID);


                if (warehouse == nullptr)
                {
                    cout << endl;

                    cout << "Warning: Warehouse "
                        << warehouseID
                        << " not found."
                        << endl;

                    continue;
                }


                if (material == nullptr)
                {
                    cout << endl;

                    cout << "Warning: Material "
                        << materialID
                        << " not found."
                        << endl;

                    continue;
                }


                if (!warehouse->addMaterial(
                    material,
                    quantity))
                {
                    cout << endl;

                    cout << "Warning: Could not load inventory "
                        << materialID
                        << " into warehouse "
                        << warehouseID
                        << endl;
                }
            }
        }

        // ========================================================
        // LOAD PRODUCTS
        // ========================================================

        if (!workbook.contains("Products"))
        {
            cout << endl;

            cout << "Products sheet not found."
                << endl;
        }
        else
        {
            xlnt::worksheet productsSheet =
                workbook.sheet_by_title("Products");


            for (auto row :
                productsSheet.rows(false))
            {
                if (row[0].row() == 1)
                {
                    continue;
                }


                string id =
                    row[0].value<string>();


                if (id.empty())
                {
                    continue;
                }


                string name =
                    row[1].value<string>();


                string description =
                    row[2].value<string>();


                // Main Warehouse ID: added after the Products sheet
                // already existed for some users, so an older file
                // simply has no column D - defaults to 0 ("none set")
                // in that case, same as any newly created Product.

                int mainWarehouseID = 0;

                try
                {
                    mainWarehouseID =
                        row[3].value<int>();
                }
                catch (...)
                {
                    mainWarehouseID = 0;
                }


                Product product(
                    id,
                    name,
                    description,
                    mainWarehouseID);

                // Optional column E: own Safety Stock (blank/older
                // files = use the default)
                try
                {
                    if (row.length() > 4)
                    {
                        product.setSafetyStockUnits(
                            row[4].value<int>());
                    }
                }
                catch (...)
                {
                }


                if (!productManager.createProduct(
                    product))
                {
                    cout << endl;

                    cout << "Warning: Could not load product "
                        << id
                        << endl;
                }
            }
        }

        // ========================================================
        // LOAD BOM
        // ========================================================

        if (!workbook.contains("BOM"))
        {
            cout << endl;

            cout << "BOM sheet not found."
                << endl;
        }
        else
        {
            xlnt::worksheet bomSheet =
                workbook.sheet_by_title("BOM");


            for (auto row :
                bomSheet.rows(false))
            {
                if (row[0].row() == 1)
                {
                    continue;
                }


                string productID =
                    row[0].value<string>();


                string materialID =
                    row[1].value<string>();


                double quantity =
                    roundQty(row[2].value<double>());


                // "Spare Part" (column D) is a newer column - an
                // older file has no such cell
                bool sparePart = false;

                if (row.length() > 3)
                {
                    string spareValue =
                        row[3].value<string>();

                    sparePart =
                        (spareValue == "Yes" ||
                         spareValue == "yes" ||
                         spareValue == "YES");
                }


                Product* product =
                    productManager.findProduct(
                        productID);


                Material* material =
                    materialManager.findMaterial(
                        materialID);


                if (product == nullptr)
                {
                    cout << endl;

                    cout << "Warning: Product "
                        << productID
                        << " not found."
                        << endl;

                    continue;
                }


                if (material == nullptr)
                {
                    cout << endl;

                    cout << "Warning: Material "
                        << materialID
                        << " not found for product "
                        << productID
                        << endl;

                    continue;
                }


                if (!product->addBOMItem(
                    materialID,
                    quantity,
                    sparePart))
                {
                    cout << endl;

                    cout << "Warning: Could not load BOM item."
                        << endl;
                }
            }
        }

        // ========================================================
        // LOAD COMPLETED
        // ========================================================

        if (movementLogger != nullptr)
        {
            movementLogger->logSystemEvent(
                "DATA LOAD",
                "File: " + filename);
        }

        return true;
    }
    catch (const exception& e)
    {
        cout << endl;

        cout << "Error loading Excel file: "
            << e.what()
            << endl;

        return false;
    }
}