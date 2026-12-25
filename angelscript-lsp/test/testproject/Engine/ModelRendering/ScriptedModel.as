shared class ScriptedModel : IRenderableInterface
{
    array<ScriptedMesh@> meshes = array<ScriptedMesh@>();
    aabb3df boundingBox;


    int getMeshCount() const { return meshes.length(); }
    const ScriptedMesh@ getMesh(int index) const { return meshes[index]; }
    ScriptedMesh@ getMesh(int index) { return meshes[index]; }

    void addMesh(ScriptedMesh@ mesh)
    {
        meshes.insertLast(mesh);
    }

    /* Implement IRenderableInterface */
    const aabb3df& getBoundingBox() const { return boundingBox; }
    void setBoundingBox(const aabb3df&in box) { boundingBox = box; }
    void recalculateBoundingBox()
    {
        boundingBox = aabb3df();
        for (uint i = 0; i < meshes.length(); ++i)
        {
            meshes[i].recalculateBoundingBox();
            aabb3df b = meshes[i].getBoundingBox();
            boundingBox.addInternalPoint(b.MaxEdge);
            boundingBox.addInternalPoint(b.MinEdge);
        }
    }


    void Draw(VideoDriver@ driver)
    {
        for (uint i = 0; i < meshes.length(); ++i)
        {
            meshes[i].Draw(driver);
        }
    }
}