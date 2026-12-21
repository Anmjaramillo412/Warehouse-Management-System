#include "ProjectionManager.h"

#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <filesystem>
#include <algorithm>
#include <ctime>

using namespace std;

namespace fs = std::filesystem;


// ================================================================
// TODAY (ISO "YYYY-MM-DD"), for deciding whether a Projection's
// deadline has passed - see getOpenRequiredQuantity().
// ================================================================

static string todayISO()
{
    time_t now = time(nullptr);

    tm localTm = *localtime(&now);

    char buffer[11];

    strftime(
        buffer,
        sizeof(buffer),
        "%Y-%m-%d",
        &localTm);

    return string(buffer);
}


// ================================================================
// EFFECTIVE DEADLINE FOR ORDERING
// ================================================================
// Deadlines are "YYYY-MM-DD" so plain string comparison already sorts
// them earliest-first. A Projection with NO deadline at all is treated
// as the furthest-out, least-urgent date possible for THIS comparison
// only (deciding which open Projections count toward which other open
// Projection's shared material need) - it does not change whether a
// no-deadline Projection itself stays "open" (see the separate
// stillActive check in getOpenRequiredQuantity(), which always treats
// an empty deadline as active).

static string effectiveDeadlineForOrdering(const string& deadline)
{
    return deadline.empty() ? "9999-12-31" : deadline;
}


// ================================================================
// FIELD SANITIZING (free text fields must not break the format)
// ================================================================

static string sanitizeProjectionField(const string& value)
{
    string result = value;

    replace(result.begin(), result.end(), '|', ' ');
    replace(result.begin(), result.end(), '~', ' ');
    replace(result.begin(), result.end(), ',', ';');
    replace(result.begin(), result.end(), '\n', ' ');
    replace(result.begin(), result.end(), '\r', ' ');

    return result;
}


// ================================================================
// SPLIT HELPER
// ================================================================

static vector<string> splitProjectionField(
    const string& value,
    char delimiter)
{
    vector<string> result;

    stringstream stream(value);

    string token;

    while (getline(stream, token, delimiter))
    {
        result.push_back(token);
    }

    return result;
}


// ================================================================
// CONSTRUCTOR
// ================================================================

ProjectionManager::ProjectionManager(
    ProductManager* prodManager,
    WarehouseManager* whManager,
    InventoryManager* invManager,
    MovementLogger* logger,
    string file,
    MaterialManager* matManager)
{
    productManager = prodManager;
    warehouseManager = whManager;
    inventoryManager = invManager;
    movementLogger = logger;
    materialManager = matManager;

    filename = file;

    nextNumber = 1;

    // Create parent directory if necessary

    fs::path path(filename);

    if (!path.parent_path().empty())
    {
        fs::create_directories(
            path.parent_path());
    }

    load();
}


// ================================================================
// SETTERS - DEPENDENCIES
// ================================================================

void ProjectionManager::setProductManager(
    ProductManager* manager)
{
    productManager = manager;
}


void ProjectionManager::setWarehouseManager(
    WarehouseManager* manager)
{
    warehouseManager = manager;
}


void ProjectionManager::setInventoryManager(
    InventoryManager* manager)
{
    inventoryManager = manager;
}


void ProjectionManager::setMovementLogger(
    MovementLogger* logger)
{
    movementLogger = logger;
}


void ProjectionManager::setMaterialManager(
    MaterialManager* manager)
{
    materialManager = manager;
}


// ================================================================
// GENERATE NEXT ID
// ================================================================

string ProjectionManager::generateNextID()
{
    ostringstream stream;

    stream << "PRJ-"
        << setfill('0')
        << setw(6)
        << nextNumber;

    nextNumber++;

    return stream.str();
}


// ================================================================
// GET WAREHOUSE STOCK (one material, one Warehouse)
// ================================================================

double ProjectionManager::getWarehouseStock(
    const string& materialID,
    int warehouseID) const
{
    if (warehouseManager == nullptr)
    {
        return 0;
    }

    Warehouse* warehouse =
        warehouseManager->findWarehouse(warehouseID);

    if (warehouse == nullptr)
    {
        return 0;
    }

    WarehouseNode* node =
        warehouse->findMaterial(materialID);

    return (node != nullptr) ? node->quantity : 0.0;
}


// ================================================================
// GET OPEN REQUIRED QUANTITY
// ================================================================
// Sum of this material's TRUE requirement across every currently open
// Projection tied to this Warehouse whose OWN deadline is AT OR BEFORE
// asOfDeadline (deadline-order reservation - see the header comment on
// this function in ProjectionManager.h). "Open" means not yet
// completed AND the deadline has not passed - a completed Projection
// already issued (consumed) its BOM from the Warehouse at completion
// time, so counting its requirement again here would subtract the
// same units a second time. An overdue-but-not-completed Projection is
// likewise dropped, on the assumption its plan was already acted on
// outside the system (goods issued/sold).
//
// This is computed LIVE from each open Projection's Product BOM
// (quantity * manufactureQuantity), never from that Projection's own
// recorded items list. Recorded items only hold a material once IT
// ALONE has already crossed the shortfall line for that Projection -
// so summing from items would miss a material that no single open
// Projection needs enough of on its own, even when two or more of
// them combined clearly exceed stock (e.g. two Projections each
// needing 30 and 35 units of a material with 54 in stock: neither one
// alone is short, so neither would ever record it, and the shared
// total would stay stuck at 0 forever). Summing the live BOM need of
// every open, due-at-or-before-asOf Projection instead means the true
// combined demand always shows up, regardless of which Projection's
// item list has or hasn't caught up yet.

double ProjectionManager::getOpenRequiredQuantity(
    const string& materialID,
    int warehouseID,
    const string& asOfDeadline) const
{
    double total = 0.0;

    string today =
        todayISO();

    if (productManager == nullptr)
    {
        return 0;
    }

    string asOfEffective =
        effectiveDeadlineForOrdering(asOfDeadline);

    for (const auto& projection : projections)
    {
        if (projection->getWarehouseID() != warehouseID)
        {
            continue;
        }

        if (projection->isCompleted())
        {
            continue;
        }

        const string& deadline =
            projection->getDeadline();

        bool stillActive =
            deadline.empty() ||
            deadline >= today;

        if (!stillActive)
        {
            continue;
        }

        // Deadline-order cutoff: a Projection due LATER than
        // asOfDeadline must never affect a Projection due sooner. Ties
        // (same deadline) count both ways - equally urgent Projections
        // genuinely compete for the same material.

        if (effectiveDeadlineForOrdering(deadline) > asOfEffective)
        {
            continue;
        }

        Product* product =
            productManager->findProduct(
                projection->getProductID());

        if (product == nullptr)
        {
            continue;
        }

        for (const auto& bomItem : product->getBOM())
        {
            if (bomItem.materialID != materialID)
            {
                continue;
            }

            // Same Internal Supplier skip as createProjection() /
            // refreshShortfallItems() - see those for why.

            if (materialManager != nullptr)
            {
                Material* bomMaterial =
                    materialManager->findMaterial(
                        bomItem.materialID);

                if (bomMaterial != nullptr &&
                    bomMaterial->hasInternalSupplier())
                {
                    break;
                }
            }

            total = roundQty(
                total +
                bomItem.quantity *
                projection->getManufactureQuantity());

            break;
        }
    }

    return total;
}


// ================================================================
// GET QUANTITY TO ORDER
// ================================================================
// See the header comment on this function (ProjectionManager.h) for
// why this is computed as-of one specific deadline (a Projection due
// sooner is never affected by one due later) instead of being one
// number shared identically by every open Projection.

double ProjectionManager::getQuantityToOrder(
    const string& materialID,
    int warehouseID,
    const string& asOfDeadline) const
{
    double required =
        getOpenRequiredQuantity(
            materialID,
            warehouseID,
            asOfDeadline);

    double stock =
        getWarehouseStock(materialID, warehouseID);

    double toOrder =
        roundQty(required - stock);

    return (toOrder > 0) ? toOrder : 0.0;
}


// ================================================================
// CREATE PROJECTION
// ================================================================

Projection* ProjectionManager::createProjection(
    const string& productID,
    const string& deadline,
    int manufactureQuantity,
    const string& creationDate,
    string& errorMessage,
    bool allowNoShortage)
{
    errorMessage = "";

    if (manufactureQuantity <= 0)
    {
        errorMessage =
            "Quantity to Manufacture must be greater than zero.";

        return nullptr;
    }

    if (productManager == nullptr)
    {
        errorMessage = "Product not found.";

        return nullptr;
    }

    Product* product =
        productManager->findProduct(productID);

    if (product == nullptr)
    {
        errorMessage = "Product not found.";

        return nullptr;
    }

    if (product->getBOM().empty())
    {
        errorMessage =
            "This Product has no Bill of Materials.";

        return nullptr;
    }

    // The Warehouse is no longer picked by the caller - it is always
    // this Product's own Main Warehouse (set from Modify Product), so
    // every Projection for this Product always checks stock against
    // the same, single Warehouse.

    int warehouseID =
        product->getMainWarehouseID();

    if (warehouseID == 0)
    {
        errorMessage =
            "This Product has no Main Warehouse assigned yet. "
            "Please assign one from Modify Product before creating "
            "a Projection.";

        return nullptr;
    }

    string id =
        generateNextID();

    auto projection = make_unique<Projection>(
        id,
        productID,
        warehouseID,
        deadline,
        manufactureQuantity,
        creationDate);

    for (const auto& bomItem : product->getBOM())
    {
        // A BOM material supplied by an Internal Supplier (e.g.
        // "4Tex GmbH") is internal work, not a real purchase - it is
        // skipped entirely here, the same way it is refused at
        // Procurement Order creation (see WebServer.cpp).

        if (materialManager != nullptr)
        {
            Material* bomMaterial =
                materialManager->findMaterial(
                    bomItem.materialID);

            if (bomMaterial != nullptr &&
                bomMaterial->hasInternalSupplier())
            {
                continue;
            }
        }

        double required =
            roundQty(bomItem.quantity * manufactureQuantity);

        // Every OTHER currently open Projection already competing for
        // this material in this same Warehouse - this new Projection
        // is not in the list yet, so it is naturally not counted
        // twice here; its own "required" is added on top below. This
        // new Projection's own deadline is the cutoff: only an already
        // -open Projection due at or before this new one's own
        // deadline gets summed in.

        double alreadyOpen =
            getOpenRequiredQuantity(
                bomItem.materialID,
                warehouseID,
                deadline);

        double stock =
            getWarehouseStock(
                bomItem.materialID,
                warehouseID);

        double shortfall =
            roundQty((alreadyOpen + required) - stock);

        if (shortfall > 0)
        {
            projection->addItem(
                bomItem.materialID,
                required,
                stock);
        }
    }

    if (projection->getItems().empty() && !allowNoShortage)
    {
        // Enough stock for everything - only recorded when the user
        // explicitly confirms it (allowNoShortage). It then reserves
        // its BOM need against later Projections like any other.
        errorMessage =
            "Nothing to order: enough stock for all materials.";

        return nullptr;
    }

    Projection* result =
        projection.get();

    projections.push_back(
        std::move(projection));

    save();

    if (movementLogger != nullptr)
    {
        movementLogger->log(
            "PROJECTION CREATED",
            "ID: " + id +
            " | Product: " + productID +
            " | Qty: " + to_string(manufactureQuantity) +
            " | Deadline: " + deadline);
    }

    return result;
}


// ================================================================
// COMPLETE PROJECTION (confirm production, issue BOM materials)
// ================================================================
// The "perfect connection point": once every material is ordered,
// confirming how much was actually produced consumes the BOM
// materials from the Warehouse (Goods Issue) and archives the
// Projection - it stops reserving virtual stock and disappears from
// the active Projections list. Nothing is issued unless EVERY BOM
// material has enough actual stock for the full produced quantity.

bool ProjectionManager::completeProjection(
    const string& id,
    int producedQuantity,
    const string& completionDate)
{
    lastCompleteError = "";

    Projection* projection =
        findProjection(id);

    if (projection == nullptr)
    {
        return false;
    }

    if (projection->isCompleted())
    {
        return false;
    }

    if (producedQuantity <= 0)
    {
        lastCompleteError =
            "Produced quantity must be greater than zero.";

        return false;
    }

    if (productManager == nullptr ||
        warehouseManager == nullptr ||
        inventoryManager == nullptr)
    {
        return false;
    }

    Product* product =
        productManager->findProduct(
            projection->getProductID());

    if (product == nullptr ||
        product->getBOM().empty())
    {
        lastCompleteError =
            "The Product no longer exists or has no Bill of Materials.";

        return false;
    }

    Warehouse* warehouse =
        warehouseManager->findWarehouse(
            projection->getWarehouseID());

    if (warehouse == nullptr)
    {
        lastCompleteError = "The Projection's Warehouse was not found.";

        return false;
    }

    // Check every material first - a partial Goods Issue halfway
    // through the BOM would leave inventory inconsistent.

    for (const auto& bomItem : product->getBOM())
    {
        // Spare part: counted in the Product's cost, but never
        // issued from stock when a production is confirmed.
        if (bomItem.sparePart)
        {
            continue;
        }

        // Internal Supplier material: self-made in-house, never stocked
        // - skipped, exactly as createProjection() and sellProduct()
        // do. Requiring stock of it made a Projection that needed no
        // purchase impossible to confirm.

        if (materialManager != nullptr)
        {
            Material* bomMaterial =
                materialManager->findMaterial(
                    bomItem.materialID);

            if (bomMaterial != nullptr &&
                bomMaterial->hasInternalSupplier())
            {
                continue;
            }
        }

        double needed =
            roundQty(bomItem.quantity * producedQuantity);

        WarehouseNode* node =
            warehouse->findMaterial(bomItem.materialID);

        double available =
            (node != nullptr) ? node->quantity : 0.0;

        if (qtyLess(available, needed))
        {
            string name = "";

            if (materialManager != nullptr)
            {
                Material* shortMaterial =
                    materialManager->findMaterial(bomItem.materialID);

                if (shortMaterial != nullptr)
                {
                    name = " (" + shortMaterial->getName() + ")";
                }
            }

            lastCompleteError = "Not enough stock of " +
                bomItem.materialID + name + " in Warehouse " +
                to_string(projection->getWarehouseID()) +
                ": required " + formatQty(needed) +
                ", available " + formatQty(available) + ".";

            return false;
        }
    }

    for (const auto& bomItem : product->getBOM())
    {
        // Spare part: counted in the Product's cost, but never
        // issued from stock when a production is confirmed.
        if (bomItem.sparePart)
        {
            continue;
        }

        // Internal Supplier material: self-made in-house, never stocked
        // - skipped, exactly as createProjection() and sellProduct()
        // do. Requiring stock of it made a Projection that needed no
        // purchase impossible to confirm.

        if (materialManager != nullptr)
        {
            Material* bomMaterial =
                materialManager->findMaterial(
                    bomItem.materialID);

            if (bomMaterial != nullptr &&
                bomMaterial->hasInternalSupplier())
            {
                continue;
            }
        }

        double needed =
            roundQty(bomItem.quantity * producedQuantity);

        inventoryManager->goodsIssue(
            projection->getWarehouseID(),
            bomItem.materialID,
            needed,
            "Production " + id,
            id,
            "PRODUCTION CONSUMPTION");
    }

    projection->setCompleted(
        true,
        producedQuantity,
        completionDate);

    save();

    // The Product's sale record for the movement ledger / Product
    // history: the batch that was produced and delivered.
    if (movementLogger != nullptr)
    {
        movementLogger->logStock(
            "PRODUCT SALE",
            projection->getWarehouseID(),
            "",
            "",
            0.0,
            static_cast<double>(producedQuantity),
            -1.0,
            id,
            "",
            product->getID(),
            product->getName(),
            "Production confirmed - completion date " +
            completionDate);
    }

    if (movementLogger != nullptr)
    {
        movementLogger->log(
            "PROJECTION COMPLETED",
            "ID: " + id +
            " | Produced Qty: " + to_string(producedQuantity));
    }

    return true;
}


// ================================================================
// REGISTER ITEM ORDER ATTEMPT
// ================================================================

bool ProjectionManager::registerItemOrderAttempt(
    const string& projectionID,
    const string& materialID,
    bool fullyCovered)
{
    Projection* projection =
        findProjection(projectionID);

    if (projection == nullptr)
    {
        return false;
    }

    bool found = false;

    for (const auto& item : projection->getItems())
    {
        if (item.materialID == materialID)
        {
            found = true;
            break;
        }
    }

    if (!found)
    {
        return false;
    }

    projection->registerOrderAttempt(materialID, fullyCovered);

    save();

    return true;
}


// ================================================================
// REFRESH SHORTFALL ITEMS
// ================================================================
// See the header comment on this function (ProjectionManager.h) for
// why an open Projection's item list needs to keep picking up newly-
// emerged shortfalls instead of staying frozen at creation time.

bool ProjectionManager::refreshShortfallItems(
    const string& projectionID)
{
    Projection* projection =
        findProjection(projectionID);

    if (projection == nullptr ||
        projection->isCompleted() ||
        productManager == nullptr)
    {
        return false;
    }

    Product* product =
        productManager->findProduct(
            projection->getProductID());

    if (product == nullptr)
    {
        return false;
    }

    int warehouseID =
        projection->getWarehouseID();

    bool anyAdded = false;

    for (const auto& bomItem : product->getBOM())
    {
        bool alreadyPresent = false;

        for (const auto& existing : projection->getItems())
        {
            if (existing.materialID == bomItem.materialID)
            {
                alreadyPresent = true;
                break;
            }
        }

        if (alreadyPresent)
        {
            continue;
        }

        // Same Internal Supplier skip as createProjection() - see
        // that function for why.

        if (materialManager != nullptr)
        {
            Material* bomMaterial =
                materialManager->findMaterial(
                    bomItem.materialID);

            if (bomMaterial != nullptr &&
                bomMaterial->hasInternalSupplier())
            {
                continue;
            }
        }

        // This Projection's own share, frozen into the item purely as
        // its displayed "Required" value - NOT added into the
        // shortfall check below, since this Projection is already one
        // of the open Projections getOpenRequiredQuantity() sums over
        // (it lives in the same projections list this call reads),
        // and that sum now always reads every open Projection's need
        // straight from its Product's live BOM. Adding it again here
        // would double-count it.

        double required =
            roundQty(bomItem.quantity *
            projection->getManufactureQuantity());

        double combinedRequired =
            getOpenRequiredQuantity(
                bomItem.materialID,
                warehouseID,
                projection->getDeadline());

        double stock =
            getWarehouseStock(
                bomItem.materialID,
                warehouseID);

        double shortfall =
            roundQty(combinedRequired - stock);

        if (shortfall > 0)
        {
            projection->addItem(
                bomItem.materialID,
                required,
                stock);

            anyAdded = true;
        }
    }

    if (anyAdded)
    {
        save();
    }

    return anyAdded;
}


// ================================================================
// FIND PROJECTION
// ================================================================

Projection* ProjectionManager::findProjection(
    const string& id)
{
    for (const auto& projection : projections)
    {
        if (projection->getID() == id)
        {
            return projection.get();
        }
    }

    return nullptr;
}


// ================================================================
// DELETE PROJECTION
// ================================================================

bool ProjectionManager::deleteProjection(
    const string& id)
{
    Projection* projection =
        findProjection(id);

    if (projection == nullptr)
    {
        return false;
    }

    if (projection->isCompleted())
    {
        return false;
    }

    // Not removed: the Projection is archived as Cancelled so its
    // history stays visible in Archived Projections.
    {
        time_t now = time(nullptr);

        tm localTime{};

#ifdef _WIN32
        localtime_s(&localTime, &now);
#else
        localtime_r(&now, &localTime);
#endif

        char buffer[16];

        strftime(buffer, sizeof(buffer), "%Y-%m-%d", &localTime);

        projection->setCancelled(buffer);
    }

    save();

    if (movementLogger != nullptr)
    {
        movementLogger->log(
            "PROJECTION CANCELLED",
            "ID: " + id);
    }

    return true;
}


// ================================================================
// GET PROJECTIONS
// ================================================================

const vector<unique_ptr<Projection>>&
ProjectionManager::getProjections() const
{
    return projections;
}


// ================================================================
// SAVE
// ================================================================
// Plain text format, one line per projection:
//
// id|productID|warehouseID|deadline|manufactureQuantity|creationDate|items
//
// items: each as "materialID,requiredQuantity,stockAtCreation,
// orderRegistered,orderRegistrationCount", several joined by "~"

bool ProjectionManager::save()
{
    ofstream file(filename);

    if (!file.is_open())
    {
        return false;
    }

    for (const auto& projection : projections)
    {
        string itemsField = "";

        const auto& items =
            projection->getItems();

        for (size_t i = 0; i < items.size(); i++)
        {
            if (i > 0)
            {
                itemsField += "~";
            }

            itemsField +=
                items[i].materialID + "," +
                formatQty(items[i].requiredQuantity) + "," +
                formatQty(items[i].stockAtCreation) + "," +
                (items[i].orderRegistered ? "1" : "0") + "," +
                to_string(items[i].orderRegistrationCount);
        }

        file << projection->getID() << "|"
            << sanitizeProjectionField(projection->getProductID()) << "|"
            << projection->getWarehouseID() << "|"
            << projection->getDeadline() << "|"
            << projection->getManufactureQuantity() << "|"
            << projection->getCreationDate() << "|"
            << itemsField << "|"
            << (projection->isCompleted() ? "1" : "0") << "|"
            << projection->getProducedQuantity() << "|"
            << projection->getCompletionDate() << "|"
            << (projection->isCancelled() ? "1" : "0")
            << endl;
    }

    file.close();

    return true;
}


// ================================================================
// LOAD
// ================================================================

bool ProjectionManager::load()
{
    ifstream file(filename);

    if (!file.is_open())
    {
        // No file yet - not an error, just nothing to load.
        return true;
    }

    projections.clear();

    int highestNumber = 0;

    string line;

    while (getline(file, line))
    {
        if (line.empty())
        {
            continue;
        }

        vector<string> fields =
            splitProjectionField(line, '|');

        if (fields.size() < 6)
        {
            continue;
        }

        auto projection = make_unique<Projection>(
            fields[0],
            fields[1],
            atoi(fields[2].c_str()),
            fields[3],
            atoi(fields[4].c_str()),
            fields[5]);

        if (fields.size() > 6 &&
            !fields[6].empty())
        {
            vector<string> itemTokens =
                splitProjectionField(fields[6], '~');

            for (const string& token : itemTokens)
            {
                vector<string> itemFields =
                    splitProjectionField(token, ',');

                if (itemFields.size() < 3)
                {
                    continue;
                }

                projection->addItem(
                    itemFields[0],
                    parseQty(itemFields[1]),
                    parseQty(itemFields[2]));

                if (itemFields.size() > 3)
                {
                    bool registered =
                        itemFields[3] == "1";

                    int registrationCount =
                        (itemFields.size() > 4) ?
                        atoi(itemFields[4].c_str()) : 0;

                    projection->setItemOrderState(
                        itemFields[0],
                        registered,
                        registrationCount);
                }
            }
        }

        if (fields.size() > 9)
        {
            bool completed =
                fields[7] == "1";

            int producedQuantity =
                atoi(fields[8].c_str());

            string completionDate =
                fields[9];

            projection->setCompleted(
                completed,
                producedQuantity,
                completionDate);
        }

        if (fields.size() > 10 &&
            fields[10] == "1")
        {
            projection->setCancelled(
                fields.size() > 9 ? fields[9] : "");
        }

        // Track the highest existing "PRJ-######" number so new
        // projections keep counting up instead of reusing IDs.

        string idNumberPart =
            fields[0].size() > 4 ?
            fields[0].substr(4) : "";

        int idNumber =
            atoi(idNumberPart.c_str());

        if (idNumber > highestNumber)
        {
            highestNumber = idNumber;
        }

        projections.push_back(
            std::move(projection));
    }

    file.close();

    nextNumber = highestNumber + 1;

    return true;
}


// ================================================================
// CLEAR
// ================================================================

void ProjectionManager::clear()
{
    projections.clear();

    nextNumber = 1;
}
