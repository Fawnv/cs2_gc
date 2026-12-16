{
            name: 'csgc_upgrade',
            style: (id) => 'TopSeparator',
            AvailableForItem: (id) => {
                if (InventoryAPI.IsFauxItemID(id) || InventoryAPI.IsRental(id))
                    return false;
                let root = $.GetContextPanel();
                while (root.GetParent())
                    root = root.GetParent();
                const main = root.FindChildTraverse('InventoryMain');
                if (main && main.Data().csgcCanUpgrade)
                    return main.Data().csgcCanUpgrade(id);
                return InventoryAPI.IsPotentiallyMarketable(id);
            },
            OnSelected: (id) => {
                $.DispatchEvent('ContextMenuEvent', '');
                let root = $.GetContextPanel();
                while (root.GetParent())
                    root = root.GetParent();
                const main = root.FindChildTraverse('InventoryMain');
                if (main && main.Data().csgcUpgrade)
                    main.Data().csgcUpgrade(id);
                else
                    $.Msg('[csgc upgrader] the inventory tab is not there\n');
            }
        },
        
